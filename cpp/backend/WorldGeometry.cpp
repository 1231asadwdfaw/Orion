// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Orion backend — WorldGeometry 模块。
// 2026-11-01 规范化拆分：本文件由单文件 VulkanCore.cpp 机械拆出，
// 函数体保持逐字不变；共享声明见 OrionInternal.h。

#include "OrionInternal.h"
#include "TrackingHooks.h"
#include <iterator>
#if defined(_MSC_VER) || defined(__SSE__)
#include <xmmintrin.h>
#endif

namespace
{
    // 2026-12-30（借鉴 EngineHook rt-gather/ahead.rs）：
    // orderedSections 存的是堆上离散 RTSectionAS* 指针；按 16 项前置软件预取
    // 隐藏指针追踪 DRAM 延迟，同时将每 section 的 std::hypot 换为无分支 sqrt。
    // 回退：置 kTLAS_GATHER_PREFETCH_OPT = false。
    constexpr bool kTLAS_GATHER_PREFETCH_OPT = true;
    constexpr size_t kTLAS_GATHER_PREFETCH_AHEAD = 16u;

    inline void prefetchSectionAS(const RTSectionAS* p)
    {
#if defined(_MSC_VER) || defined(__SSE__)
        if(p != nullptr)
        {
            const char* base = reinterpret_cast<const char*>(p);
            _mm_prefetch(base, _MM_HINT_T0);
            _mm_prefetch(base + 64, _MM_HINT_T0);
        }
#else
        (void)p;
#endif
    }
}

// Published with the legacy XZ snapshot under g_tlasPrimaryChunksMutex.
std::vector<uint64_t> g_primaryLodSections;

namespace
{
    // Batch AL-1: Dynamic-only rebuild fast-path & cached static terrain TLAS instances.
    std::unordered_set<uint64_t> s_trackedDynamicBlasKeys;
    bool s_trackedDynamicBlasValid = false;
    bool s_cachedOrderedTerrainValid = false;
    bool s_cachedHasAnyLodInBlas = false;
    bool s_orderedHadSlotFailure = false;
    uint64_t s_cachedTerrainBlasSerial = 0u;

    std::vector<VkAccelerationStructureInstanceKHR> s_cachedTerrainInstances;
    std::vector<VkAccelerationStructureInstanceKHR> s_dynamicInstancesScratch;
    uint32_t s_cachedTerrainWaterCount = 0u;
    float s_cachedTerrainMaxTopY = -1000.0f;
    uint64_t s_cachedTerrainInstBlasSerial = 0u;
    uint64_t s_cachedTerrainInstCullFp = 0u;
    bool s_cachedTerrainInstancesValid = false;

    uint64_t s_dynFastPathHits = 0u;
    uint64_t s_dynFastPathMisses = 0u;
    uint64_t s_terrainInstCacheHits = 0u;
    uint64_t s_terrainInstCacheMisses = 0u;

    // 2026-12-13 R9-2: 增量维护 orderedSections（按需 O(K log N) 同步本帧增删/重拟合的地形键，
    // 并行保存纯值键表 s_orderedSectionKeys 避免解引用已删指针），消除飞行期每帧 1.85~2.64ms 全表扫描排序。
    // 同时将 pCap 持锁上限从 2.0ms 压至 1.0ms。回退：置 kWorldGeomOrdAndCapR9Opt = false。
    constexpr bool kWorldGeomOrdAndCapR9Opt = true;
    constexpr double kSectionCaptureLockBudgetR9Ms = 1.0;
    std::vector<uint64_t> s_orderedSectionKeys;
    std::unordered_set<uint64_t> s_pendingOrderedErasedTerrainKeys;
    std::unordered_set<uint64_t> s_pendingOrderedUpsertedTerrainKeys;
    uint64_t s_trackedOrderedBlasSerial = 0u;
    bool s_pendingOrderedNeedsLodRescan = false;
    uint64_t s_ordIncrementalHits = 0u;

    inline bool isLodBlasSectionKey(uint64_t key)
    {
        const uint64_t spatialKey = key & SPATIAL_SECTION_KEY_MASK;
        return ((key & VOXY_LOD_RESERVED_Y) == VOXY_LOD_RESERVED_Y) ||
               isDhLodSpatialKey(spatialKey);
    }

    inline uint64_t mixU64(uint64_t h, uint64_t v)
    {
        h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        return h;
    }

    inline uint32_t floatBitsU32(float f)
    {
        uint32_t u = 0u;
        std::memcpy(&u, &f, sizeof(u));
        return u;
    }

    inline bool canonicalInstanceLess(
        const VkAccelerationStructureInstanceKHR& a,
        const VkAccelerationStructureInstanceKHR& b)
    {
        if(a.accelerationStructureReference != b.accelerationStructureReference)
        {
            return a.accelerationStructureReference < b.accelerationStructureReference;
        }
        if(a.instanceCustomIndex != b.instanceCustomIndex)
        {
            return a.instanceCustomIndex < b.instanceCustomIndex;
        }
        if(a.mask != b.mask)
        {
            return a.mask < b.mask;
        }
        return a.instanceShaderBindingTableRecordOffset <
               b.instanceShaderBindingTableRecordOffset;
    }

    // =========================================================================
    // 2026-12-21 重型架构优化：多几何体静态 Region BLAS 合并引擎（零 RT 冷编、100% 无损）
    //
    // 原理：全部命中着色器（rchit/rahit/lod_coverage）已原生按
    //   slot = gl_InstanceCustomIndexEXT + gl_GeometryIndexEXT
    // 索引 sectionVertexAddresses[]。本引擎将同一 2×4×2 区域（32×64×32m 摩天楼竖井）内
    // 同材质类的静态无 OMM 地形段直接以多 geometryCount（最多 16 个）引用原顶点缓冲
    // 构建单一硬件 Region BLAS（零顶点拷贝、零额外顶点显存），并分配专属连续 16 槽块
    // [196608..262143]。任何成员改动/卸载/驱逐时当帧即时退回独立 BLAS（0 缺失、0 卡顿）。
    // 回退：置 kREGION_BLAS_MERGE_OPT = false 逐位回到独立 Section BLAS。
    // =========================================================================
    constexpr bool kREGION_BLAS_MERGE_OPT = true;
    constexpr uint32_t kRegionShiftXZ = 1u; // 2 chunks = 32m
    constexpr uint32_t kRegionShiftY = 2u;  // 4 vertical sections = 64m
    constexpr uint32_t kRegionMinMembers = 2u;
    constexpr uint32_t kRegionMaxMembers = REGION_BLAS_BLOCK_SLOTS; // 16
    constexpr uint64_t kRegionStableDebounceFrames = 4u;
    constexpr uint32_t kMaxRegionBuildsPerFrame = 8u;
    constexpr uint32_t kMaxRegionBuildTrisPerFrame = 220000u;
    constexpr double kMaxRegionBuildCpuMsPerFrame = 1.0;
    constexpr VkDeviceSize kMaxTotalRegionBlasBytes = 192ull * 1024ull * 1024ull;
    constexpr double kRegionBlasBuildVramCeiling = 0.845;
    constexpr double kRegionBlasEvictVramCeiling = 0.895;
    constexpr uint32_t kRegionCompactPoolSize = 64u;
    constexpr uint32_t kRegionCompactMaxPending = 32u;

    inline int32_t regionSignExtend(uint64_t value, int bits)
    {
        const uint64_t mask = 1ull << (bits - 1);
        return static_cast<int32_t>((value ^ mask) - mask);
    }

    inline int32_t regionFloorDivPow2(int32_t v, uint32_t shift)
    {
        return v >= 0 ? (v >> shift) : ~((~v) >> shift);
    }

    inline uint64_t makeRegionBlasKey(uint64_t spatialKey, uint64_t geometryClass)
    {
        const int32_t sx = regionSignExtend(spatialKey & 0x3FFFFFull, 22);
        const int32_t sz = regionSignExtend((spatialKey >> 22) & 0x3FFFFFull, 22);
        const int32_t sy = regionSignExtend((spatialKey >> 44) & 0xFFFFull, 16);
        const int32_t rx = regionFloorDivPow2(sx, kRegionShiftXZ);
        const int32_t rz = regionFloorDivPow2(sz, kRegionShiftXZ);
        const int32_t ry = regionFloorDivPow2(sy, kRegionShiftY);
        // 4-bit class key (OPAQUE=1, OMM=2, ALPHA=3, WATER=4, OMM_LEAVES=9; zero collision)
        const uint64_t cls = (geometryClass >> 60u) & 0xFull;
        return cls |
            (static_cast<uint64_t>(static_cast<uint32_t>(rx + 0x80000) & 0xFFFFFu) << 4u) |
            (static_cast<uint64_t>(static_cast<uint32_t>(rz + 0x80000) & 0xFFFFFu) << 24u) |
            (static_cast<uint64_t>(static_cast<uint32_t>(ry + 0x8000) & 0xFFFFu) << 44u);
    }

    inline VkDeviceSize regionBlasScratchAlign()
    {
        static const VkDeviceSize s_align = []() -> VkDeviceSize
        {
            if(g_physicalDevice == VK_NULL_HANDLE)
            {
                return 256u;
            }
            VkPhysicalDeviceAccelerationStructurePropertiesKHR asProps{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR
            };
            VkPhysicalDeviceProperties2 props2{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2
            };
            props2.pNext = &asProps;
            vkGetPhysicalDeviceProperties2(g_physicalDevice, &props2);
            const VkDeviceSize minAlign = static_cast<VkDeviceSize>(
                asProps.minAccelerationStructureScratchOffsetAlignment);
            return minAlign > 256u ? minAlign : 256u;
        }();
        return s_align;
    }

    struct RegionMemberInfo
    {
        uint64_t classKey = 0u;
        uint64_t spatialKey = 0u;
        uint64_t contentSerial = 0u;
        VkDeviceAddress vertexAddress = 0u;
        VkDeviceSize vertexBytes = 0u;
        VkDeviceSize vertexMotionOffset = 0u;
        uint32_t vertexStride = 32u;
        uint32_t triangleCount = 0u;
        bool indexedGeometry = false;
        float worldX = 0.0f;
        float worldY = 0.0f;
        float worldZ = 0.0f;
        uint64_t chunkColKey = 0u;
    };

    struct RTRegionBLAS
    {
        uint64_t regionKey = 0u;
        uint64_t geometryClass = 0u;
        bool opaqueGeometry = false;
        VkBuffer blasBuffer = VK_NULL_HANDLE;
        VkAccelerationStructureKHR blas = VK_NULL_HANDLE;
        VkDeviceAddress blasAddress = 0u;
        VkDeviceSize blasBytes = 0u;
        VkDeviceSize buildScratchSize = 0u;
        uint32_t blasMemorySlab = 0u;
        uint32_t blasMemoryChunk = 0u;
        VkDeviceSize blasMemoryChunkBytes = 0u;
        bool hasBlasMemoryChunk = false;
        uint32_t baseSlot = 0u;
        uint64_t memberSigHash = 0u;
        uint32_t totalTriangles = 0u;
        bool compactCapable = false;
        bool compacted = false;
        std::vector<RegionMemberInfo> members;
    };

    struct PendingRegionCompactQuery
    {
        uint64_t regionKey = 0u;
        VkAccelerationStructureKHR origBlas = VK_NULL_HANDLE;
        VkDeviceSize origBytes = 0u;
        uint32_t queryIndex = 0u;
        uint64_t buildFrameSerial = 0u;
    };

    struct RegionDebounceState
    {
        uint64_t sigHash = 0u;
        uint64_t stableSinceFrame = 0u;
    };

    std::unordered_map<uint64_t, RTRegionBLAS> s_regionBlasMap;
    std::unordered_map<uint64_t, RegionDebounceState> s_regionDebounceMap;
    // 2026-12-21 Route 1: Sorted flat vector (0 heap node churn, rebuilt ONLY on s_regionBlasVersion change).
    std::vector<uint64_t> s_activeRegionMergedMemberKeys;
    uint64_t s_activeMergedMemberVersion = ~0ull;
    uint64_t s_regionLastTerrainSerial = ~0ull;
    bool s_regionLastEntityEmpty = true;
    bool s_regionLastAllowBuilds = false;
    uint32_t s_regionLastMergedSecCount = 0u;
    uint32_t s_regionLastTotalEligible = 0u;
    std::atomic<uint64_t> s_regionNextWakeFrame{0u};
    static constexpr bool kROUTE1_GEOM_CPU_ZERO_BUBBLE_OPT = true;
    VkQueryPool s_regionCompactQueryPool = VK_NULL_HANDLE;
    std::vector<uint32_t> s_freeRegionCompactQueries;
    std::vector<PendingRegionCompactQuery> s_pendingRegionCompactions;
    uint64_t s_regionBlasVersion = 0u;
    VkDeviceSize s_totalRegionBlasBytes = 0u;
    uint64_t s_regionBlasTotalBuilds = 0u;
    uint64_t s_regionBlasTotalRetires = 0u;
    uint64_t s_regionBlasTotalCompacted = 0u;
    uint64_t s_regionBlasCompactSavedBytes = 0u;
    std::atomic<bool> s_regionHasPendingMerges{false};

    void initRegionCompactResources()
    {
        if(s_regionCompactQueryPool != VK_NULL_HANDLE || g_device == VK_NULL_HANDLE)
        {
            return;
        }
        VkQueryPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        poolInfo.queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR;
        poolInfo.queryCount = kRegionCompactPoolSize;
        if(vkCreateQueryPool(g_device, &poolInfo, nullptr, &s_regionCompactQueryPool) != VK_SUCCESS)
        {
            s_regionCompactQueryPool = VK_NULL_HANDLE;
            return;
        }
        s_freeRegionCompactQueries.clear();
        s_freeRegionCompactQueries.reserve(kRegionCompactPoolSize);
        for(uint32_t i = kRegionCompactPoolSize; i > 0u; --i)
        {
            s_freeRegionCompactQueries.push_back(i - 1u);
        }
    }

    void destroyRegionCompactResources()
    {
        if(g_device != VK_NULL_HANDLE && s_regionCompactQueryPool != VK_NULL_HANDLE)
        {
            vkDestroyQueryPool(g_device, s_regionCompactQueryPool, nullptr);
        }
        s_regionCompactQueryPool = VK_NULL_HANDLE;
        s_freeRegionCompactQueries.clear();
        s_pendingRegionCompactions.clear();
        s_regionBlasTotalCompacted = 0u;
        s_regionBlasCompactSavedBytes = 0u;
    }

    void enqueueRegionBlasCompactionQuery(VkCommandBuffer cmd, RTRegionBLAS& reg)
    {
        if(!reg.compactCapable || reg.compacted ||
           reg.blas == VK_NULL_HANDLE || cmd == VK_NULL_HANDLE)
        {
            return;
        }
        auto cmdWriteProps = getCmdWriteAccelerationStructuresProperties();
        if(!cmdWriteProps)
        {
            return;
        }
        initRegionCompactResources();
        if(s_regionCompactQueryPool == VK_NULL_HANDLE || s_freeRegionCompactQueries.empty())
        {
            return;
        }
        const uint32_t queryIndex = s_freeRegionCompactQueries.back();
        s_freeRegionCompactQueries.pop_back();
        vkCmdResetQueryPool(cmd, s_regionCompactQueryPool, queryIndex, 1u);
        cmdWriteProps(
            cmd,
            1u,
            &reg.blas,
            VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR,
            s_regionCompactQueryPool,
            queryIndex);
        s_pendingRegionCompactions.push_back(PendingRegionCompactQuery{
            reg.regionKey,
            reg.blas,
            reg.blasBytes,
            queryIndex,
            g_perfL10FrameSerial
        });
    }

    bool recordPendingRegionBlasCompactions(
        VkCommandBuffer cmd,
        std::vector<BlasCompactedAddressRemap>& outRemaps)
    {
        if(cmd == VK_NULL_HANDLE ||
           s_regionCompactQueryPool == VK_NULL_HANDLE ||
           s_pendingRegionCompactions.empty())
        {
            return false;
        }
        auto cmdCopyAS = getCmdCopyAccelerationStructure();
        auto createAS = getCreateAccelerationStructure();
        auto getASAddress = getGetAccelerationStructureDeviceAddress();
        if(!cmdCopyAS || !createAS || !getASAddress)
        {
            return false;
        }

        std::vector<PendingRegionCompactQuery> remaining;
        remaining.reserve(s_pendingRegionCompactions.size());
        uint32_t compactedThisFrame = 0u;
        constexpr uint32_t kMaxRegionCompactionsPerFrame = 8u;
        bool anyCompacted = false;

        for(size_t i = 0u; i < s_pendingRegionCompactions.size(); ++i)
        {
            const PendingRegionCompactQuery& entry = s_pendingRegionCompactions[i];
            if(g_perfL10FrameSerial < entry.buildFrameSerial + 2u ||
               compactedThisFrame >= kMaxRegionCompactionsPerFrame)
            {
                remaining.push_back(entry);
                continue;
            }
            uint64_t compactedSize = 0u;
            const VkResult qr = vkGetQueryPoolResults(
                g_device,
                s_regionCompactQueryPool,
                entry.queryIndex,
                1u,
                sizeof(uint64_t),
                &compactedSize,
                sizeof(uint64_t),
                VK_QUERY_RESULT_64_BIT);
            if(qr == VK_NOT_READY)
            {
                remaining.push_back(entry);
                continue;
            }
            s_freeRegionCompactQueries.push_back(entry.queryIndex);
            if(qr != VK_SUCCESS)
            {
                continue;
            }

            auto regIt = s_regionBlasMap.find(entry.regionKey);
            if(regIt == s_regionBlasMap.end())
            {
                continue;
            }
            RTRegionBLAS& reg = regIt->second;
            if(reg.blas != entry.origBlas || reg.compacted || !reg.hasBlasMemoryChunk)
            {
                continue;
            }
            reg.compacted = true;

            if(compactedSize == 0u ||
               compactedSize + 4096u >= reg.blasBytes ||
               compactedSize > (reg.blasBytes * 7u) / 8u)
            {
                continue;
            }

            VkBuffer newBuf = VK_NULL_HANDLE;
            VkBufferCreateInfo bufInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bufInfo.size = compactedSize;
            bufInfo.usage =
                VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
            bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            if(vkCreateBuffer(g_device, &bufInfo, nullptr, &newBuf) != VK_SUCCESS)
            {
                continue;
            }
            VkMemoryRequirements memReq{};
            vkGetBufferMemoryRequirements(g_device, newBuf, &memReq);
            const uint32_t memType = findMemoryType(
                g_physicalDevice,
                memReq.memoryTypeBits,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

            VkDeviceMemory newMem = VK_NULL_HANDLE;
            VkDeviceSize newOffset = 0u;
            VkDeviceSize newChunkBytes = 0u;
            uint32_t newSlab = 0u;
            uint32_t newChunk = 0u;
            if(!acquireSectionMemory(
                   memReq.size,
                   std::max<VkDeviceSize>(memReq.alignment, 256u),
                   memType,
                   newMem,
                   newOffset,
                   newChunkBytes,
                   newSlab,
                   newChunk,
                   sectionPoolChunkWasteLog2(),
                   /*allowColdAlloc=*/true))
            {
                vkDestroyBuffer(g_device, newBuf, nullptr);
                continue;
            }
            if(vkBindBufferMemory(g_device, newBuf, newMem, newOffset) != VK_SUCCESS)
            {
                releaseSectionMemory(newSlab, newChunk);
                vkDestroyBuffer(g_device, newBuf, nullptr);
                continue;
            }

            VkAccelerationStructureKHR newAs = VK_NULL_HANDLE;
            VkAccelerationStructureCreateInfoKHR createInfo{
                VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR
            };
            createInfo.buffer = newBuf;
            createInfo.offset = 0u;
            createInfo.size = compactedSize;
            createInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
            if(createAS(g_device, &createInfo, nullptr, &newAs) != VK_SUCCESS)
            {
                releaseSectionMemory(newSlab, newChunk);
                vkDestroyBuffer(g_device, newBuf, nullptr);
                continue;
            }

            VkAccelerationStructureDeviceAddressInfoKHR addrInfo{
                VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR
            };
            addrInfo.accelerationStructure = newAs;
            const VkDeviceAddress newAddr = getASAddress(g_device, &addrInfo);

            VkCopyAccelerationStructureInfoKHR copyInfo{
                VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR
            };
            copyInfo.src = reg.blas;
            copyInfo.dst = newAs;
            copyInfo.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR;
            cmdCopyAS(cmd, &copyInfo);

            const VkDeviceAddress oldAddr = reg.blasAddress;
            const VkDeviceSize oldBytes = reg.blasBytes;
            RTSectionAS oldBlasOnly{};
            oldBlasOnly.sectionKey = reg.regionKey;
            oldBlasOnly.blas = reg.blas;
            oldBlasOnly.blasBuffer = reg.blasBuffer;
            oldBlasOnly.blasAddress = oldAddr;
            oldBlasOnly.blasBytes = oldBytes;
            oldBlasOnly.blasMemorySlab = reg.blasMemorySlab;
            oldBlasOnly.blasMemoryChunk = reg.blasMemoryChunk;
            oldBlasOnly.blasMemoryChunkBytes = reg.blasMemoryChunkBytes;
            oldBlasOnly.hasBlasMemoryChunk = true;
            retireSectionAS(oldBlasOnly);

            reg.blas = newAs;
            reg.blasBuffer = newBuf;
            reg.blasAddress = newAddr;
            reg.blasBytes = compactedSize;
            reg.blasMemorySlab = newSlab;
            reg.blasMemoryChunk = newChunk;
            reg.blasMemoryChunkBytes = newChunkBytes;
            reg.hasBlasMemoryChunk = true;

            if(oldBytes > compactedSize)
            {
                const VkDeviceSize saved = oldBytes - compactedSize;
                s_regionBlasCompactSavedBytes += saved;
                if(saved <= s_totalRegionBlasBytes)
                {
                    s_totalRegionBlasBytes -= saved;
                }
            }
            ++s_regionBlasTotalCompacted;
            ++s_regionBlasVersion;
            outRemaps.push_back(BlasCompactedAddressRemap{oldAddr, newAddr});
            ++compactedThisFrame;
            anyCompacted = true;
        }

        s_pendingRegionCompactions.swap(remaining);
        if(anyCompacted)
        {
            VkMemoryBarrier compactBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            compactBarrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
            compactBarrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
            vkCmdPipelineBarrier(
                cmd,
                VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                0u,
                1u,
                &compactBarrier,
                0u,
                nullptr,
                0u,
                nullptr);
        }
        return anyCompacted;
    }

    inline bool isSectionRegionMergeEligible(const RTSectionAS& section)
    {
        if(section.blas == VK_NULL_HANDLE ||
           section.blasAddress == 0u ||
           section.vertexAddress == 0u ||
           section.triangleCount == 0u ||
           section.hasDynamicRing ||
           section.hasOpacityMicromap ||
           section.pendingRefit ||
           section.pendingInPlaceRebuild ||
           isDynamicSpatialKey(section.sectionKey) ||
           isDynamicBlasClass(section.sectionKey) ||
           isLodBlasSectionKey(section.sectionKey) ||
           sectionRoleOf(section) != SECTION_ROLE_TERRAIN)
        {
            return false;
        }

        const uint64_t geometryClass = section.sectionKey & ~SPATIAL_SECTION_KEY_MASK;
        if(geometryClass != SECTION_AS_CLASS_OPAQUE &&
           geometryClass != SECTION_AS_CLASS_ALPHA &&
           geometryClass != SECTION_AS_CLASS_WATER &&
           geometryClass != SECTION_AS_CLASS_OMM &&
           geometryClass != SECTION_AS_CLASS_OMM_LEAVES)
        {
            return false;
        }

        const uint64_t spatialKey = section.sectionKey & SPATIAL_SECTION_KEY_MASK;
        const int32_t sy = regionSignExtend((spatialKey >> 44) & 0xFFFFull, 16);
        return sy >= -64 && sy <= 512;
    }

    void retireRegionBlasEntry(RTRegionBLAS& region)
    {
        if(region.blasBytes <= s_totalRegionBlasBytes)
        {
            s_totalRegionBlasBytes -= region.blasBytes;
        }
        else
        {
            s_totalRegionBlasBytes = 0u;
        }

        if(region.baseSlot >= REGION_BLAS_SLOT_BASE)
        {
            retireRegionVertexAddressBlock(region.baseSlot, g_perfL10FrameSerial);
            region.baseSlot = 0u;
        }

        if(region.blas != VK_NULL_HANDLE || region.blasBuffer != VK_NULL_HANDLE)
        {
            RTSectionAS blasOnly{};
            blasOnly.sectionKey = region.regionKey;
            blasOnly.blas = region.blas;
            blasOnly.blasBuffer = region.blasBuffer;
            blasOnly.blasAddress = region.blasAddress;
            blasOnly.blasBytes = region.blasBytes;
            blasOnly.blasMemorySlab = region.blasMemorySlab;
            blasOnly.blasMemoryChunk = region.blasMemoryChunk;
            blasOnly.blasMemoryChunkBytes = region.blasMemoryChunkBytes;
            blasOnly.hasBlasMemoryChunk = region.hasBlasMemoryChunk;
            retireSectionAS(blasOnly);
            region.blas = VK_NULL_HANDLE;
            region.blasBuffer = VK_NULL_HANDLE;
            region.blasAddress = 0u;
            region.hasBlasMemoryChunk = false;
        }

        ++s_regionBlasTotalRetires;
        ++s_regionBlasVersion;
    }

    void retireAllRegionBLASes()
    {
        for(auto& kv : s_regionBlasMap)
        {
            retireRegionBlasEntry(kv.second);
        }
        s_regionBlasMap.clear();
        s_regionDebounceMap.clear();
        s_activeRegionMergedMemberKeys.clear();
        s_activeMergedMemberVersion = ~0ull;
        s_regionLastTerrainSerial = ~0ull;
        s_regionLastMergedSecCount = 0u;
        s_totalRegionBlasBytes = 0u;
        s_regionHasPendingMerges.store(false, std::memory_order_relaxed);
        s_regionNextWakeFrame.store(0u, std::memory_order_relaxed);
    }

    bool createRegionBlasResource(
        uint64_t regionKey,
        uint64_t geometryClass,
        uint64_t sigHash,
        std::vector<RegionMemberInfo>&& members,
        RTRegionBLAS& outRegion)
    {
        auto getBuildSizes = getGetAccelerationStructureBuildSizes();
        auto createAS = getCreateAccelerationStructure();
        auto getASAddress = getGetAccelerationStructureDeviceAddress();
        if(!getBuildSizes || !createAS || !getASAddress || members.empty() ||
           members.size() > kRegionMaxMembers)
        {
            return false;
        }

        const bool opaqueGeometry = (geometryClass == SECTION_AS_CLASS_OPAQUE);
        const uint32_t geomCount = static_cast<uint32_t>(members.size());

        std::array<VkAccelerationStructureGeometryKHR, kRegionMaxMembers> geoms{};
        std::array<uint32_t, kRegionMaxMembers> maxPrimCounts{};
        std::array<GPUSectionVertexAddress, kRegionMaxMembers> slotEntries{};
        uint32_t totalTris = 0u;

        for(uint32_t g = 0u; g < geomCount; ++g)
        {
            const RegionMemberInfo& m = members[g];
            VkAccelerationStructureGeometryTrianglesDataKHR tri{
                VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR
            };
            tri.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
            tri.vertexData.deviceAddress = m.vertexAddress;
            tri.vertexStride = static_cast<VkDeviceSize>(m.vertexStride);
            if(m.indexedGeometry)
            {
                tri.maxVertex = static_cast<uint32_t>(m.vertexBytes / m.vertexStride) - 1u;
                tri.indexType = VK_INDEX_TYPE_UINT16;
                tri.indexData.deviceAddress = sectionQuadIndexAddress();
            }
            else
            {
                tri.maxVertex = m.triangleCount * 3u - 1u;
                tri.indexType = VK_INDEX_TYPE_NONE_KHR;
            }

            geoms[g] = VkAccelerationStructureGeometryKHR{
                VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR
            };
            geoms[g].geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            geoms[g].flags = opaqueGeometry ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0u;
            geoms[g].geometry.triangles = tri;

            maxPrimCounts[g] = m.triangleCount;
            totalTris += m.triangleCount;

            GPUSectionVertexAddress entry{};
            entry.addressLo = static_cast<uint32_t>(m.vertexAddress & 0xFFFFFFFFull);
            entry.addressHi = static_cast<uint32_t>(m.vertexAddress >> 32u);
            entry.motionOffset = static_cast<uint32_t>(m.vertexMotionOffset);
            entry.vertexStride = m.indexedGeometry ? (m.vertexStride | 1u) : m.vertexStride;
            slotEntries[g] = entry;
        }

        const bool compactCapable =
            getCmdWriteAccelerationStructuresProperties() != nullptr &&
            getCmdCopyAccelerationStructure() != nullptr;

        VkAccelerationStructureBuildGeometryInfoKHR buildInfo{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR
        };
        buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        buildInfo.flags =
            VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
            (compactCapable ? VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR : 0u);
        buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        buildInfo.geometryCount = geomCount;
        buildInfo.pGeometries = geoms.data();

        VkAccelerationStructureBuildSizesInfoKHR sizesInfo{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR
        };
        getBuildSizes(
            g_device,
            VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
            &buildInfo,
            maxPrimCounts.data(),
            &sizesInfo);

        if(sizesInfo.accelerationStructureSize == 0u ||
           s_totalRegionBlasBytes + sizesInfo.accelerationStructureSize > kMaxTotalRegionBlasBytes)
        {
            return false;
        }

        uint32_t baseSlot = 0u;
        if(!allocateRegionVertexAddressBlock(slotEntries.data(), geomCount, baseSlot))
        {
            return false;
        }

        VkBuffer blasBuf = VK_NULL_HANDLE;
        VkBufferCreateInfo bufInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bufInfo.size = sizesInfo.accelerationStructureSize;
        bufInfo.usage =
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if(vkCreateBuffer(g_device, &bufInfo, nullptr, &blasBuf) != VK_SUCCESS)
        {
            retireRegionVertexAddressBlock(baseSlot, g_perfL10FrameSerial);
            return false;
        }

        VkMemoryRequirements memReq{};
        vkGetBufferMemoryRequirements(g_device, blasBuf, &memReq);
        const uint32_t memType = findMemoryType(
            g_physicalDevice,
            memReq.memoryTypeBits,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

        VkDeviceMemory blasMem = VK_NULL_HANDLE;
        VkDeviceSize blasOffset = 0u;
        VkDeviceSize chunkBytes = 0u;
        uint32_t slabIdx = 0u;
        uint32_t chunkIdx = 0u;
        if(!acquireSectionMemory(
               memReq.size,
               std::max<VkDeviceSize>(memReq.alignment, 256u),
               memType,
               blasMem,
               blasOffset,
               chunkBytes,
               slabIdx,
               chunkIdx,
               sectionPoolChunkWasteLog2(),
               /*allowColdAlloc=*/true))
        {
            vkDestroyBuffer(g_device, blasBuf, nullptr);
            retireRegionVertexAddressBlock(baseSlot, g_perfL10FrameSerial);
            return false;
        }

        if(vkBindBufferMemory(g_device, blasBuf, blasMem, blasOffset) != VK_SUCCESS)
        {
            releaseSectionMemory(slabIdx, chunkIdx);
            vkDestroyBuffer(g_device, blasBuf, nullptr);
            retireRegionVertexAddressBlock(baseSlot, g_perfL10FrameSerial);
            return false;
        }

        VkAccelerationStructureKHR blasHandle = VK_NULL_HANDLE;
        VkAccelerationStructureCreateInfoKHR createInfo{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR
        };
        createInfo.buffer = blasBuf;
        createInfo.offset = 0u;
        createInfo.size = sizesInfo.accelerationStructureSize;
        createInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        if(createAS(g_device, &createInfo, nullptr, &blasHandle) != VK_SUCCESS)
        {
            releaseSectionMemory(slabIdx, chunkIdx);
            vkDestroyBuffer(g_device, blasBuf, nullptr);
            retireRegionVertexAddressBlock(baseSlot, g_perfL10FrameSerial);
            return false;
        }

        VkAccelerationStructureDeviceAddressInfoKHR addrInfo{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR
        };
        addrInfo.accelerationStructure = blasHandle;
        const VkDeviceAddress blasAddr = getASAddress(g_device, &addrInfo);

        outRegion = {};
        outRegion.regionKey = regionKey;
        outRegion.geometryClass = geometryClass;
        outRegion.opaqueGeometry = opaqueGeometry;
        outRegion.blasBuffer = blasBuf;
        outRegion.blas = blasHandle;
        outRegion.blasAddress = blasAddr;
        outRegion.blasBytes = sizesInfo.accelerationStructureSize;
        outRegion.buildScratchSize = sizesInfo.buildScratchSize;
        outRegion.blasMemorySlab = slabIdx;
        outRegion.blasMemoryChunk = chunkIdx;
        outRegion.blasMemoryChunkBytes = chunkBytes;
        outRegion.hasBlasMemoryChunk = true;
        outRegion.baseSlot = baseSlot;
        outRegion.memberSigHash = sigHash;
        outRegion.totalTriangles = totalTris;
        outRegion.compactCapable = compactCapable;
        outRegion.compacted = false;
        outRegion.members = std::move(members);

        s_totalRegionBlasBytes += outRegion.blasBytes;
        ++s_regionBlasTotalBuilds;
        ++s_regionBlasVersion;
        return true;
    }

    void updateAndScheduleRegionBLASes(
        const std::vector<RTSectionAS*>& orderedSections,
        const std::vector<RTSectionAS*>& sectionsNeedingBuild,
        bool entityInstancesEmpty,
        std::vector<uint64_t>& outRegionBuildsThisFrame)
    {
        outRegionBuildsThisFrame.clear();

        if(!kREGION_BLAS_MERGE_OPT)
        {
            if(!s_regionBlasMap.empty())
            {
                retireAllRegionBLASes();
            }
            s_regionHasPendingMerges.store(false, std::memory_order_relaxed);
            return;
        }

        reapRetiredRegionVertexAddressBlocks();

        const double curVramRatio =
            (g_vramGovernor.available && g_vramGovernor.budgetMb > 1.0)
                ? (g_vramGovernor.usedMb / g_vramGovernor.budgetMb)
                : 0.0;
        const double freeVramMb =
            (g_vramGovernor.available && g_vramGovernor.budgetMb > 1.0)
                ? (g_vramGovernor.budgetMb - g_vramGovernor.usedMb)
                : 4096.0;
        const bool vramForceEvict =
            (curVramRatio >= kRegionBlasEvictVramCeiling) ||
            (freeVramMb < 450.0);
        if(vramForceEvict)
        {
            if(!s_regionBlasMap.empty())
            {
                retireAllRegionBLASes();
            }
            s_regionHasPendingMerges.store(false, std::memory_order_relaxed);
            s_regionNextWakeFrame.store(0u, std::memory_order_relaxed);
            return;
        }

        const bool vramAllowNewBuilds =
            (curVramRatio < kRegionBlasBuildVramCeiling) &&
            (freeVramMb >= 750.0) &&
            (s_totalRegionBlasBytes < kMaxTotalRegionBlasBytes) &&
            (s_pendingRegionCompactions.size() < kRegionCompactMaxPending);

        bool anyStaticBuilding = false;
        for(const RTSectionAS* sec : sectionsNeedingBuild)
        {
            if(sec != nullptr && !isDynamicSpatialKey(sec->sectionKey))
            {
                anyStaticBuilding = true;
                break;
            }
        }

        // 2026-12-21 Route 1 O(1) Fast-Path Skip:
        // When static terrain BLAS topology hasn't changed, no static section is building,
        // and no scheduled Region debounce/compaction wake frame is due, skip O(N) scan completely!
        if(kROUTE1_GEOM_CPU_ZERO_BUBBLE_OPT &&
           !anyStaticBuilding &&
           g_terrainBlasMutationSerial == s_regionLastTerrainSerial &&
           entityInstancesEmpty == s_regionLastEntityEmpty &&
           (!vramAllowNewBuilds || s_regionLastAllowBuilds) &&
           (!s_regionHasPendingMerges.load(std::memory_order_relaxed) ||
            g_perfL10FrameSerial < s_regionNextWakeFrame.load(std::memory_order_relaxed)))
        {
            static uint64_t s_lastRegionLogFrameFast = 0u;
            if(g_perfL10FrameSerial >= s_lastRegionLogFrameFast + 600u)
            {
                s_lastRegionLogFrameFast = g_perfL10FrameSerial;
                const uint32_t activeRegions = static_cast<uint32_t>(s_regionBlasMap.size());
                const int32_t savedInst =
                    static_cast<int32_t>(s_regionLastMergedSecCount) - static_cast<int32_t>(activeRegions);
                std::ostringstream oss;
                oss << std::fixed << std::setprecision(1)
                    << "[REGION BLAS] active=" << activeRegions
                    << " mergedSec=" << s_regionLastMergedSecCount << "/" << s_regionLastTotalEligible
                    << " savedInst=" << savedInst
                    << " blasMB=" << (static_cast<double>(s_totalRegionBlasBytes) / 1048576.0)
                    << " compactN=" << s_regionBlasTotalCompacted
                    << " compactSavedMB=" << (static_cast<double>(s_regionBlasCompactSavedBytes) / 1048576.0)
                    << " builds=" << s_regionBlasTotalBuilds
                    << " retired=" << s_regionBlasTotalRetires
                    << " vramRatio=" << std::setprecision(3) << curVramRatio
                    << " pending=" << (s_regionHasPendingMerges.load(std::memory_order_relaxed) ? 1 : 0);
                RTLog(oss.str());
            }
            return;
        }

        static std::vector<uint64_t> s_buildingKeys;
        s_buildingKeys.clear();
        if(anyStaticBuilding)
        {
            for(const RTSectionAS* sec : sectionsNeedingBuild)
            {
                if(sec != nullptr && !isDynamicSpatialKey(sec->sectionKey))
                {
                    s_buildingKeys.push_back(sec->sectionKey);
                }
            }
            std::sort(s_buildingKeys.begin(), s_buildingKeys.end());
        }

        // Zero-allocation flat bucket construction (replaces ~500 heap std::vector allocs/frame)
        struct FlatSecEntry
        {
            uint64_t regionKey;
            uint64_t geomClass;
            const RTSectionAS* sec;
        };
        static std::vector<FlatSecEntry> s_flatEntries;
        s_flatEntries.clear();
        s_flatEntries.reserve(orderedSections.size());

        uint32_t totalEligibleSections = 0u;
        for(const RTSectionAS* sec : orderedSections)
        {
            if(sec == nullptr || !isSectionRegionMergeEligible(*sec))
            {
                continue;
            }
            if(!entityInstancesEmpty &&
               g_entityMeshInstances.find(sec->sectionKey) != g_entityMeshInstances.end())
            {
                continue;
            }
            if(!s_buildingKeys.empty() &&
               std::binary_search(s_buildingKeys.begin(), s_buildingKeys.end(), sec->sectionKey))
            {
                continue;
            }
            ++totalEligibleSections;
            const uint64_t spatialKey = sec->sectionKey & SPATIAL_SECTION_KEY_MASK;
            const uint64_t geomClass = sec->sectionKey & ~SPATIAL_SECTION_KEY_MASK;
            s_flatEntries.push_back(FlatSecEntry{
                makeRegionBlasKey(spatialKey, geomClass),
                geomClass,
                sec});
        }

        std::sort(
            s_flatEntries.begin(),
            s_flatEntries.end(),
            [](const FlatSecEntry& a, const FlatSecEntry& b)
            {
                if(a.regionKey != b.regionKey)
                {
                    return a.regionKey < b.regionKey;
                }
                return a.sec->sectionKey < b.sec->sectionKey;
            });

        struct BucketSpan
        {
            uint64_t regionKey;
            uint64_t geomClass;
            uint32_t offset;
            uint32_t count;
            uint64_t sigHash;
        };
        static std::vector<BucketSpan> s_bucketSpans;
        s_bucketSpans.clear();
        for(size_t i = 0u; i < s_flatEntries.size(); )
        {
            const uint64_t rk = s_flatEntries[i].regionKey;
            const uint64_t gc = s_flatEntries[i].geomClass;
            size_t j = i + 1u;
            while(j < s_flatEntries.size() && s_flatEntries[j].regionKey == rk)
            {
                ++j;
            }
            const uint32_t cnt = static_cast<uint32_t>(
                std::min<size_t>(j - i, kRegionMaxMembers));
            if(cnt >= kRegionMinMembers)
            {
                uint64_t h = 0xcbf29ce484222325ull;
                h = mixU64(h, static_cast<uint64_t>(cnt));
                for(uint32_t k = 0u; k < cnt; ++k)
                {
                    const RTSectionAS* s = s_flatEntries[i + k].sec;
                    h = mixU64(h, s->sectionKey);
                    h = mixU64(h, s->contentSerial);
                    h = mixU64(h, static_cast<uint64_t>(s->vertexAddress));
                    h = mixU64(h, static_cast<uint64_t>(s->triangleCount));
                }
                s_bucketSpans.push_back(BucketSpan{
                    rk, gc, static_cast<uint32_t>(i), cnt, h});
            }
            i = j;
        }

        auto findSpan = [&](uint64_t rk) -> const BucketSpan*
        {
            auto it = std::lower_bound(
                s_bucketSpans.begin(),
                s_bucketSpans.end(),
                rk,
                [](const BucketSpan& sp, uint64_t key) { return sp.regionKey < key; });
            if(it != s_bucketSpans.end() && it->regionKey == rk)
            {
                return &(*it);
            }
            return nullptr;
        };

        // 1. Validate all live Region BLASes; retire any stale/changed/disappeared region immediately.
        for(auto it = s_regionBlasMap.begin(); it != s_regionBlasMap.end(); )
        {
            const BucketSpan* sp = findSpan(it->first);
            if(sp != nullptr && sp->sigHash == it->second.memberSigHash)
            {
                ++it;
            }
            else
            {
                retireRegionBlasEntry(it->second);
                it = s_regionBlasMap.erase(it);
            }
        }

        // Prune stale debounce entries
        for(auto it = s_regionDebounceMap.begin(); it != s_regionDebounceMap.end(); )
        {
            if(findSpan(it->first) == nullptr)
            {
                it = s_regionDebounceMap.erase(it);
            }
            else
            {
                ++it;
            }
        }

        // 2. Debounce and collect ready merge candidates (pace behind compaction so transient VRAM stays <25MB)
        struct MergeCandidate
        {
            uint32_t spanIndex = 0u;
            uint32_t memberCount = 0u;
            uint64_t regionKey = 0u;
        };
        static std::vector<MergeCandidate> s_candidates;
        s_candidates.clear();
        bool anyWaitingDebounce = false;
        uint64_t earliestWakeFrame = UINT64_MAX;

        if(vramAllowNewBuilds)
        {
            for(uint32_t si = 0u; si < static_cast<uint32_t>(s_bucketSpans.size()); ++si)
            {
                const BucketSpan& sp = s_bucketSpans[si];
                if(s_regionBlasMap.find(sp.regionKey) != s_regionBlasMap.end())
                {
                    continue;
                }
                auto& deb = s_regionDebounceMap[sp.regionKey];
                if(deb.sigHash != sp.sigHash)
                {
                    deb.sigHash = sp.sigHash;
                    deb.stableSinceFrame = g_perfL10FrameSerial;
                    anyWaitingDebounce = true;
                    earliestWakeFrame = std::min(earliestWakeFrame, deb.stableSinceFrame + kRegionStableDebounceFrames);
                }
                else if(g_perfL10FrameSerial >= deb.stableSinceFrame + kRegionStableDebounceFrames)
                {
                    s_candidates.push_back(MergeCandidate{
                        si, sp.count, sp.regionKey
                    });
                }
                else
                {
                    anyWaitingDebounce = true;
                    earliestWakeFrame = std::min(earliestWakeFrame, deb.stableSinceFrame + kRegionStableDebounceFrames);
                }
            }
        }

        if(!s_candidates.empty())
        {
            std::sort(
                s_candidates.begin(),
                s_candidates.end(),
                [](const MergeCandidate& a, const MergeCandidate& b)
                {
                    if(a.memberCount != b.memberCount)
                    {
                        return a.memberCount > b.memberCount;
                    }
                    return a.regionKey < b.regionKey;
                });

            const auto buildStart = std::chrono::steady_clock::now();
            uint32_t builtCount = 0u;
            uint32_t builtTris = 0u;

            for(const MergeCandidate& cand : s_candidates)
            {
                if(builtCount >= kMaxRegionBuildsPerFrame)
                {
                    break;
                }
                if(builtCount > 0u)
                {
                    const double elapsedMs = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - buildStart).count();
                    if(elapsedMs >= kMaxRegionBuildCpuMsPerFrame ||
                       builtTris >= kMaxRegionBuildTrisPerFrame)
                    {
                        break;
                    }
                }

                const BucketSpan& sp = s_bucketSpans[cand.spanIndex];
                std::vector<RegionMemberInfo> members;
                members.reserve(sp.count);
                for(uint32_t k = 0u; k < sp.count; ++k)
                {
                    const RTSectionAS* s = s_flatEntries[sp.offset + k].sec;
                    const uint64_t sk = s->sectionKey & SPATIAL_SECTION_KEY_MASK;
                    RegionMemberInfo m{};
                    m.classKey = s->sectionKey;
                    m.spatialKey = sk;
                    m.contentSerial = s->contentSerial;
                    m.vertexAddress = s->vertexAddress;
                    m.vertexBytes = s->vertexBytes;
                    m.vertexMotionOffset = s->vertexMotionOffset;
                    m.vertexStride = s->vertexStride;
                    m.triangleCount = s->triangleCount;
                    m.indexedGeometry = s->indexedGeometry;
                    m.worldX = static_cast<float>(regionSignExtend(sk & 0x3FFFFFull, 22)) * 16.0f + 8.0f;
                    m.worldZ = static_cast<float>(regionSignExtend((sk >> 22) & 0x3FFFFFull, 22)) * 16.0f + 8.0f;
                    m.worldY = static_cast<float>(regionSignExtend((sk >> 44) & 0xFFFFull, 16)) * 16.0f + 8.0f;
                    const uint32_t cxU = static_cast<uint32_t>(sectionKeyColumnX(sk));
                    const uint32_t czU = static_cast<uint32_t>(sectionKeyColumnZ(sk));
                    m.chunkColKey = (static_cast<uint64_t>(cxU) << 32u) | static_cast<uint64_t>(czU);
                    members.push_back(m);
                }

                RTRegionBLAS created{};
                if(createRegionBlasResource(
                       sp.regionKey,
                       sp.geomClass,
                       sp.sigHash,
                       std::move(members),
                       created))
                {
                    builtTris += created.totalTriangles;
                    s_regionBlasMap.emplace(sp.regionKey, std::move(created));
                    outRegionBuildsThisFrame.push_back(sp.regionKey);
                    ++builtCount;
                }
            }

            if(builtCount < s_candidates.size())
            {
                anyWaitingDebounce = true;
                earliestWakeFrame = std::min(earliestWakeFrame, g_perfL10FrameSerial + 1u);
            }
        }

        const bool hasPendingCompact = !s_pendingRegionCompactions.empty();
        if(hasPendingCompact)
        {
            earliestWakeFrame = std::min(earliestWakeFrame, g_perfL10FrameSerial + 3u);
        }
        const bool pendingNow = anyWaitingDebounce || hasPendingCompact;
        s_regionHasPendingMerges.store(pendingNow, std::memory_order_relaxed);
        s_regionNextWakeFrame.store(
            pendingNow ? earliestWakeFrame : 0u,
            std::memory_order_relaxed);

        // 3. Rebuild sorted merged-member skip vector ONLY when s_regionBlasVersion changed!
        if(s_activeMergedMemberVersion != s_regionBlasVersion)
        {
            s_activeRegionMergedMemberKeys.clear();
            for(const auto& kv : s_regionBlasMap)
            {
                for(const RegionMemberInfo& m : kv.second.members)
                {
                    s_activeRegionMergedMemberKeys.push_back(m.classKey);
                }
            }
            std::sort(s_activeRegionMergedMemberKeys.begin(), s_activeRegionMergedMemberKeys.end());
            s_activeMergedMemberVersion = s_regionBlasVersion;
        }
        const uint32_t mergedSecCount = static_cast<uint32_t>(s_activeRegionMergedMemberKeys.size());
        s_regionLastTerrainSerial = g_terrainBlasMutationSerial;
        s_regionLastEntityEmpty = entityInstancesEmpty;
        s_regionLastAllowBuilds = vramAllowNewBuilds;
        s_regionLastMergedSecCount = mergedSecCount;
        s_regionLastTotalEligible = totalEligibleSections;

        static uint64_t s_lastRegionLogFrame = 0u;
        if(g_perfL10FrameSerial >= s_lastRegionLogFrame + 600u)
        {
            s_lastRegionLogFrame = g_perfL10FrameSerial;
            const uint32_t activeRegions = static_cast<uint32_t>(s_regionBlasMap.size());
            const int32_t savedInst =
                static_cast<int32_t>(mergedSecCount) - static_cast<int32_t>(activeRegions);
            std::ostringstream oss;
            oss << std::fixed << std::setprecision(1)
                << "[REGION BLAS] active=" << activeRegions
                << " mergedSec=" << mergedSecCount << "/" << totalEligibleSections
                << " savedInst=" << savedInst
                << " blasMB=" << (static_cast<double>(s_totalRegionBlasBytes) / 1048576.0)
                << " compactN=" << s_regionBlasTotalCompacted
                << " compactSavedMB=" << (static_cast<double>(s_regionBlasCompactSavedBytes) / 1048576.0)
                << " builds=" << s_regionBlasTotalBuilds
                << " retired=" << s_regionBlasTotalRetires
                << " vramRatio=" << std::setprecision(3) << curVramRatio
                << " pending=" << (anyWaitingDebounce ? 1 : 0);
            RTLog(oss.str());
        }
    }

    void recordRegionBlasBuildWaves(
        VkCommandBuffer cmd,
        const std::vector<uint64_t>& regionKeysToBuild,
        VkDeviceAddress scratchBaseAddress,
        const VkMemoryBarrier& asBuildBarrier)
    {
        if(cmd == VK_NULL_HANDLE || regionKeysToBuild.empty() || scratchBaseAddress == 0u)
        {
            return;
        }
        auto cmdBuild = getCmdBuildAccelerationStructures();
        if(!cmdBuild)
        {
            return;
        }

        const VkDeviceSize align = regionBlasScratchAlign();
        constexpr VkDeviceSize kMaxRegionWaveScratchBytes = 16ull * 1024ull * 1024ull;

        std::vector<RTRegionBLAS*> liveRegions;
        liveRegions.reserve(regionKeysToBuild.size());
        for(uint64_t rKey : regionKeysToBuild)
        {
            auto it = s_regionBlasMap.find(rKey);
            if(it != s_regionBlasMap.end() && it->second.blas != VK_NULL_HANDLE &&
               !it->second.members.empty())
            {
                liveRegions.push_back(&it->second);
            }
        }
        if(liveRegions.empty())
        {
            return;
        }

        size_t cursor = 0u;
        while(cursor < liveRegions.size())
        {
            size_t waveEnd = cursor;
            VkDeviceSize waveScratch = 0u;
            std::vector<VkDeviceSize> offsets;
            while(waveEnd < liveRegions.size())
            {
                const VkDeviceSize req = std::max<VkDeviceSize>(liveRegions[waveEnd]->buildScratchSize, 256u);
                const VkDeviceSize alignedReq = (req + align - 1u) & ~(align - 1u);
                if(waveEnd > cursor && waveScratch + alignedReq > kMaxRegionWaveScratchBytes)
                {
                    break;
                }
                offsets.push_back(waveScratch);
                waveScratch += alignedReq;
                ++waveEnd;
            }

            const size_t waveN = waveEnd - cursor;
            size_t totalGeoms = 0u;
            for(size_t i = 0u; i < waveN; ++i)
            {
                totalGeoms += liveRegions[cursor + i]->members.size();
            }

            std::vector<VkAccelerationStructureGeometryKHR> allGeoms;
            std::vector<VkAccelerationStructureBuildRangeInfoKHR> allRanges;
            allGeoms.reserve(totalGeoms);
            allRanges.reserve(totalGeoms);
            std::vector<VkAccelerationStructureBuildGeometryInfoKHR> buildInfos(waveN);
            std::vector<const VkAccelerationStructureBuildRangeInfoKHR*> rangePtrs(waveN);

            for(size_t i = 0u; i < waveN; ++i)
            {
                const RTRegionBLAS& reg = *liveRegions[cursor + i];
                const size_t geomBase = allGeoms.size();
                for(const RegionMemberInfo& m : reg.members)
                {
                    VkAccelerationStructureGeometryTrianglesDataKHR tri{
                        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR
                    };
                    tri.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
                    tri.vertexData.deviceAddress = m.vertexAddress;
                    tri.vertexStride = static_cast<VkDeviceSize>(m.vertexStride);
                    if(m.indexedGeometry)
                    {
                        tri.maxVertex = static_cast<uint32_t>(m.vertexBytes / m.vertexStride) - 1u;
                        tri.indexType = VK_INDEX_TYPE_UINT16;
                        tri.indexData.deviceAddress = sectionQuadIndexAddress();
                    }
                    else
                    {
                        tri.maxVertex = m.triangleCount * 3u - 1u;
                        tri.indexType = VK_INDEX_TYPE_NONE_KHR;
                    }

                    VkAccelerationStructureGeometryKHR g{
                        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR
                    };
                    g.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
                    g.flags = reg.opaqueGeometry ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0u;
                    g.geometry.triangles = tri;
                    allGeoms.push_back(g);

                    VkAccelerationStructureBuildRangeInfoKHR r{};
                    r.primitiveCount = m.triangleCount;
                    allRanges.push_back(r);
                }

                buildInfos[i] = VkAccelerationStructureBuildGeometryInfoKHR{
                    VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR
                };
                buildInfos[i].type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
                buildInfos[i].flags =
                    VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
                    (reg.compactCapable ? VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR : 0u);
                buildInfos[i].mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
                buildInfos[i].dstAccelerationStructure = reg.blas;
                buildInfos[i].geometryCount = static_cast<uint32_t>(reg.members.size());
                buildInfos[i].pGeometries = allGeoms.data() + geomBase;
                buildInfos[i].scratchData.deviceAddress = scratchBaseAddress + offsets[i];
                rangePtrs[i] = allRanges.data() + geomBase;
            }

            cmdBuild(
                cmd,
                static_cast<uint32_t>(waveN),
                buildInfos.data(),
                rangePtrs.data());

            vkCmdPipelineBarrier(
                cmd,
                VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                0,
                1,
                &asBuildBarrier,
                0,
                nullptr,
                0,
                nullptr);

            for(size_t i = 0u; i < waveN; ++i)
            {
                enqueueRegionBlasCompactionQuery(cmd, *liveRegions[cursor + i]);
            }

            cursor = waveEnd;
        }
    }
}

bool hasPendingRegionBlasMerges()
{
    return kREGION_BLAS_MERGE_OPT &&
           s_regionHasPendingMerges.load(std::memory_order_relaxed) &&
           (g_perfL10FrameSerial >= s_regionNextWakeFrame.load(std::memory_order_relaxed));
}

void destroyAllRegionBLASes()
{
    for(auto& kv : s_regionBlasMap)
    {
        RTRegionBLAS& region = kv.second;
        if(region.blas != VK_NULL_HANDLE || region.blasBuffer != VK_NULL_HANDLE)
        {
            RTSectionAS blasOnly{};
            blasOnly.sectionKey = region.regionKey;
            blasOnly.blas = region.blas;
            blasOnly.blasBuffer = region.blasBuffer;
            blasOnly.blasAddress = region.blasAddress;
            blasOnly.blasBytes = region.blasBytes;
            blasOnly.blasMemorySlab = region.blasMemorySlab;
            blasOnly.blasMemoryChunk = region.blasMemoryChunk;
            blasOnly.blasMemoryChunkBytes = region.blasMemoryChunkBytes;
            blasOnly.hasBlasMemoryChunk = region.hasBlasMemoryChunk;
            destroySectionAS(blasOnly);
        }
    }
    s_regionBlasMap.clear();
    s_regionDebounceMap.clear();
    s_activeRegionMergedMemberKeys.clear();
    s_activeMergedMemberVersion = ~0ull;
    s_regionLastTerrainSerial = ~0ull;
    s_regionLastMergedSecCount = 0u;
    s_totalRegionBlasBytes = 0u;
    s_regionBlasVersion = 0u;
    s_regionHasPendingMerges.store(false, std::memory_order_relaxed);
    s_regionNextWakeFrame.store(0u, std::memory_order_relaxed);
    destroyRegionCompactResources();
    resetRegionVertexAddressAllocator();
}


// === 核心逻辑：批量更新 Bindless 纹理描述符集 ===
// === 新增：全局几何体动态重建核心 ===
bool rebuildWorldGeometry(
    size_t maxSectionUpdates,
    bool handOnlyDynamic
)
{
    if(
        g_device == VK_NULL_HANDLE ||
        g_rtCommandPool == VK_NULL_HANDLE ||
        g_queue == VK_NULL_HANDLE
    )
    {
        return true;
    }

    ensureGeometryCaptureWorker();

    g_geometryRebuildCallTotal += 1u;

    RTXMarkPhase("geometry:entry");

    {
        const bool previousBuildPending =
            sectionRebuildFenceGateEnabled() &&
            g_sectionRetirementFencesReady &&
            g_sectionRetirementRing[g_currentRetirementSlot].fencePending;

        if(previousBuildPending)
        {
            const VkFence previousBuildFence =
                g_sectionRetirementFences[g_currentRetirementSlot];

            VkResult fenceStatus =
                vkGetFenceStatus(g_device, previousBuildFence);

            if(
                fenceStatus == VK_NOT_READY &&
                SECTION_REBUILD_FENCE_WAIT_MS > 0u
            )
            {
                fenceStatus = vkWaitForFences(
                    g_device,
                    1,
                    &previousBuildFence,
                    VK_TRUE,
                    static_cast<uint64_t>(SECTION_REBUILD_FENCE_WAIT_MS) * 1000000ull
                );
            }

            if(
                fenceStatus == VK_NOT_READY ||
                fenceStatus == VK_TIMEOUT
            )
            {
                g_geometryFenceDeferredCount += 1u;
                return false;
            }

            check(
                fenceStatus,
                "poll previous Section build fence failed"
            );

            reapSignaledRetirements();
        }
    }

    const auto perfL10RebuildStart =
        std::chrono::steady_clock::now();

    double perfL10QueueIdleMilliseconds =
        0.0;

    bool forceReset = false;

    // 2026-11-07i：这里持有的是 arena 视图，split 已在捕获点还池。
    // 因此不再需要"函数退出时归还 split"的 RAII。
    std::vector<
        std::pair<
            uint64_t,
            CaptureArenaSegment
        >
    > sectionUpdates;
    std::unordered_set<uint64_t> activeDirtyDynamicClasses;
    bool handOnlySkipEmpty = false;



    const auto preLoopLockWaitStart = std::chrono::steady_clock::now();

    const auto geometryLockWaitBudget =
        std::chrono::milliseconds(geometryPreLoopLockWaitMs());
    bool preLoopLockAcquired = geometryLockWaitBudget.count() <= 0;

    // 2026-12-25 (§148): Signal background capture worker to yield g_chunkMutex immediately
    // between sections while the render thread is waiting to acquire it.
    struct RenderThreadChunkLockSignal
    {
        bool active = false;
        explicit RenderThreadChunkLockSignal(bool enable) : active(enable)
        {
            if(active)
            {
                g_renderThreadWantsChunkLock.store(true, std::memory_order_release);
            }
        }
        ~RenderThreadChunkLockSignal()
        {
            if(active)
            {
                g_renderThreadWantsChunkLock.store(false, std::memory_order_release);
            }
        }
    };

    {
        const RenderThreadChunkLockSignal lockWaitSignal(!preLoopLockAcquired);

        if(!preLoopLockAcquired)
        {
            if(g_chunkMutex.try_lock_for(geometryLockWaitBudget))
            {
                preLoopLockAcquired = true;
                g_geometryPreLoopLockSkips = 0u;
            }
        }

        if(!preLoopLockAcquired)
        {
            ++g_geometryPreLoopLockSkips;

            if(g_geometryPreLoopLockSkips >= 5u)
            {
                preLoopLockAcquired = g_chunkMutex.try_lock_for(
                    std::chrono::milliseconds(SECTION_PRELOOP_LOCK_FALLBACK_MS));

                if(preLoopLockAcquired)
                {
                    g_geometryPreLoopLockSkips = 0u;
                }
                else
                {
                    static bool s_lockFallbackDeferLogged = false;

                    if(!s_lockFallbackDeferLogged)
                    {
                        s_lockFallbackDeferLogged = true;
                        RTLog(
                            "[GEOMETRY LOCK] deferred after the bounded fallback "
                            "wait (geometry will catch up on a later frame)"
                        );
                    }
                }
            }
        }
    }

    if(!preLoopLockAcquired)
    {
        return false;
    }

    {
        const double lockWaitMs =
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - preLoopLockWaitStart).count();

        if(lockWaitMs > g_geometryMaxPreLoopLockWaitMs)
        {
            g_geometryMaxPreLoopLockWaitMs = lockWaitMs;
        }
    }

    {
        std::lock_guard<std::timed_mutex>
            lock(
                g_chunkMutex,
                std::adopt_lock
            );


        forceReset =
            g_forceSectionASReset;


        if(vramGovernorMode() >= 2 && !g_nonResidentSections.empty())
        {
            const CameraUBO* rehydrateUbo =
                g_cameraUboMapped != nullptr
                    ? static_cast<const CameraUBO*>(g_cameraUboMapped)
                    : nullptr;

            // 2026-11-03：补回半径必须**严格小于**驱逐半径（Hysteresis 的本意）。
            // 超预算时驱逐用的是 keepRadius = 96×(1-0.25) = 72，驱逐半径
            // = 72×1.25 = 90（见下面 VRAM_EVICT_SHRINK_RADIUS）；而这里原来用
            // 未 shrink 的 96 ⇒ 补回 96 > 驱逐 90，落在 90~96 格之间的 Section
            // 每一帧"补回 → 下一帧又被驱逐"，永久乒乓：那圈几何反复进出 TLAS，
            // 表现为太阳阴影/远景色块逐帧抖。这里按同一 shrink 计算，
            // 补回 72 < 驱逐 90，留 18 格带宽（> 一个 Section 的 16 格）。
            static constexpr bool kVRAM_EMERGENCY_CEILING_OPT = true;
            const double curVramRatio =
                (g_vramGovernor.budgetMb > 0.0)
                    ? (g_vramGovernor.usedMb / g_vramGovernor.budgetMb)
                    : 0.0;
            const bool vramEmergency =
                kVRAM_EMERGENCY_CEILING_OPT && (curVramRatio >= 0.94);

            float rehydrateRadius = vramEvictKeepRadius() *
                (g_vramGovernor.over ? (1.0f - 0.25f) : 1.0f);
            if(vramEmergency)
            {
                rehydrateRadius = std::min(rehydrateRadius, 128.0f);
            }
            const float rehydrateRadiusSq = rehydrateRadius * rehydrateRadius;

            const size_t rehydrateQuota = vramRehydratePerPass();
            size_t rehydrated = 0u;

            for(auto it = g_nonResidentSections.begin();
                it != g_nonResidentSections.end() &&
                rehydrated < rehydrateQuota;)
            {
                const uint64_t spatialKey =
                    *it & SPATIAL_SECTION_KEY_MASK;

                float centerX = 0.0f;
                float centerY = 0.0f;
                float centerZ = 0.0f;
                vramSectionCenterFromSpatialKey(
                    spatialKey,
                    centerX,
                    centerY,
                    centerZ
                );

                const float dx = centerX - (rehydrateUbo ? rehydrateUbo->playerX : 0.0f);
                const float dy = centerY - (rehydrateUbo ? rehydrateUbo->playerY : 0.0f);
                const float dz = centerZ - (rehydrateUbo ? rehydrateUbo->playerZ : 0.0f);

                if(dx * dx + dy * dy + dz * dz <= rehydrateRadiusSq)
                {
                    g_dirtySectionKeys.insert(spatialKey);
                    it = g_nonResidentSections.erase(it);
                    ++rehydrated;
                    ++g_vramRehydratedSections;
                }
                else
                {
                    ++it;
                }
            }
        }


        if(forceReset)
        {
            {
                std::lock_guard<std::mutex> capturedLock(g_capturedSectionsMutex);
                resetCapturedSectionsLocked();
            }

            std::unordered_map<
                uint64_t,
                CaptureArenaSegment
            > mergedSections;


            for(const auto& layerEntry : g_chunkMeshes)
            {
                const uint64_t spatialSectionKey =
                    layerEntry.first &
                    SPATIAL_SECTION_KEY_MASK;

                if(mergedSections.find(spatialSectionKey) != mergedSections.end())
                {
                    continue;
                }

                // 2026-11-07i：临时 split 填完 → 打包 → commit 进 arena → 还池。
                SectionGeometrySplit split = takeSectionSplitFromPool();

                geometryCaptureSectionLocked(spatialSectionKey, split);
                packSectionSplitBucketsLocked(spatialSectionKey, split);

                mergedSections[spatialSectionKey] = captureArenaCommit(split);
                returnSectionSplitToPool(std::move(split));
            }


            g_geometryForceResetCount.fetch_add(1u, std::memory_order_relaxed);
            RTLog(
                "[RT GEOMETRY] force reset: synchronous full rebuild of " +
                std::to_string(mergedSections.size()) +
                " section(s), frame=" + std::to_string(g_perfL10FrameSerial)
            );

            sectionUpdates.reserve(
                mergedSections.size()
            );


            for(auto& sectionEntry : mergedSections)
            {
                sectionUpdates.emplace_back(
                    sectionEntry.first,
                    std::move(
                        sectionEntry.second
                    )
                );
            }
        }
        else if(handOnlyDynamic)
        {
            if(g_dirtyDynamicClassKeys.erase(HAND_RT_LAYER_KEY) > 0u)
            {
                activeDirtyDynamicClasses.insert(HAND_RT_LAYER_KEY);
                SectionGeometrySplit split = takeSectionSplitFromPool();
                geometryCaptureSectionLocked(
                    ENTITY_RT_SPATIAL_KEY,
                    split,
                    &activeDirtyDynamicClasses);
                sectionUpdates.emplace_back(
                    ENTITY_RT_SPATIAL_KEY,
                    captureArenaCommit(split));
                returnSectionSplitToPool(std::move(split));
            }
            else
            {
                handOnlySkipEmpty = true;
            }

            bool anyEntitySpatialRemaining = false;
            for(uint64_t remKey : g_dirtyDynamicClassKeys)
            {
                if((remKey & SPATIAL_SECTION_KEY_MASK) == ENTITY_RT_SPATIAL_KEY)
                {
                    anyEntitySpatialRemaining = true;
                    break;
                }
            }
            if(!anyEntitySpatialRemaining)
            {
                g_dirtySectionKeys.erase(ENTITY_RT_SPATIAL_KEY);
            }

            refreshDhLodSpatialSnapshotLocked();
            g_forceSectionASReset = false;
            bool capturedPending = false;
            {
                std::lock_guard<std::mutex> capturedLock(g_capturedSectionsMutex);
                capturedPending =
                    g_capturedSections.size() > g_capturedSectionsHead;
            }
            g_worldGeometryDirty.store(
                !g_dirtySectionKeys.empty() || capturedPending,
                std::memory_order_release
            );
        }
        else
        {
            // 2026-12-25 (§146A/§148): Pace bulk immobile static-entity cache buckets
            // (<= 2 buckets/frame AND <= 2MB cumulative vertex payload, always >= 1 bucket)
            // while keeping all moving dynamic entities / player / hand / particles 0-latency.
            // Eliminates 32-38 MB single-frame pCap=12ms & staging=6.8ms spikes.
            // Rollback: set kSTATIC_BUCKET_CAPTURE_PACE_OPT = false.
            static constexpr bool kSTATIC_BUCKET_CAPTURE_PACE_OPT = true;
            static constexpr size_t kMAX_STATIC_BUCKETS_PER_FRAME = 2u;
            static constexpr size_t kMAX_STATIC_BUCKET_BYTES_PER_FRAME = 2ull * 1024ull * 1024ull;
            if constexpr (kSTATIC_BUCKET_CAPTURE_PACE_OPT)
            {
                size_t staticBucketsTaken = 0u;
                size_t staticBytesTaken = 0u;
                for(auto it = g_dirtyDynamicClassKeys.begin(); it != g_dirtyDynamicClassKeys.end(); )
                {
                    const uint64_t dk = *it;
                    if(isStaticEntityCacheSpatialKey(dk))
                    {
                        const auto meshIt = g_chunkMeshes.find(dk);
                        const size_t bucketBytes =
                            (meshIt != g_chunkMeshes.end())
                                ? (meshIt->second.size() * sizeof(Vertex))
                                : 0u;
                        const bool withinPace =
                            (staticBucketsTaken == 0u) ||
                            (staticBucketsTaken < kMAX_STATIC_BUCKETS_PER_FRAME &&
                             staticBytesTaken + bucketBytes <= kMAX_STATIC_BUCKET_BYTES_PER_FRAME);
                        if(withinPace)
                        {
                            activeDirtyDynamicClasses.insert(dk);
                            it = g_dirtyDynamicClassKeys.erase(it);
                            ++staticBucketsTaken;
                            staticBytesTaken += bucketBytes;
                        }
                        else
                        {
                            ++it;
                        }
                    }
                    else
                    {
                        activeDirtyDynamicClasses.insert(dk);
                        it = g_dirtyDynamicClassKeys.erase(it);
                    }
                }
            }
            else
            {
                activeDirtyDynamicClasses.swap(g_dirtyDynamicClassKeys);
            }

            const size_t batchCap =
                std::min(maxSectionUpdates, effectiveSectionRebuildBatchCap());

            const bool cursorMode = captureQueueCursorEnabled();

            std::vector<CapturedSectionUpdate> capturedBatch;
            {
                std::lock_guard<std::mutex> capturedLock(g_capturedSectionsMutex);

                if(cursorMode)
                {
                    const size_t available =
                        g_capturedSections.size() - g_capturedSectionsHead;

                    const size_t take =
                        std::min(available, batchCap);

                    capturedBatch.assign(
                        std::make_move_iterator(
                            g_capturedSections.begin() + g_capturedSectionsHead),
                        std::make_move_iterator(
                            g_capturedSections.begin() + g_capturedSectionsHead + take));

                    g_capturedSectionsHead += take;

                    if(g_capturedSectionsHead >= 256u &&
                       g_capturedSectionsHead * 2u >= g_capturedSections.size())
                    {
                        g_capturedSections.erase(
                            g_capturedSections.begin(),
                            g_capturedSections.begin() + g_capturedSectionsHead);
                        g_capturedSectionsHead = 0u;
                    }
                }
                else
                {
                    capturedBatch.swap(g_capturedSections);
                }
            }

            std::vector<uint64_t> dirtyDynamicSpatialKeys;
            for(uint64_t key : g_dirtySectionKeys)
            {
                if(isDynamicSpatialKey(key))
                {
                    if constexpr (kSTATIC_BUCKET_CAPTURE_PACE_OPT)
                    {
                        const uint64_t staticFullKey =
                            (ENTITY_RT_LAYER_INDEX << 60ull) | (key & SPATIAL_SECTION_KEY_MASK);
                        if(isStaticEntityCacheSpatialKey(key) &&
                           g_dirtyDynamicClassKeys.find(staticFullKey) != g_dirtyDynamicClassKeys.end())
                        {
                            continue; // Deferred to next frame; stays in both dirty sets.
                        }
                    }
                    dirtyDynamicSpatialKeys.push_back(key);
                }
            }
            for(uint64_t dynClassKey : activeDirtyDynamicClasses)
            {
                const uint64_t sp = dynClassKey & SPATIAL_SECTION_KEY_MASK;
                if(std::find(dirtyDynamicSpatialKeys.begin(), dirtyDynamicSpatialKeys.end(), sp) ==
                   dirtyDynamicSpatialKeys.end())
                {
                    dirtyDynamicSpatialKeys.push_back(sp);
                }
            }
            std::sort(dirtyDynamicSpatialKeys.begin(), dirtyDynamicSpatialKeys.end());

            const size_t adoptedCount =
                std::min(capturedBatch.size(), batchCap);
            if(!cursorMode && adoptedCount < capturedBatch.size())
            {
                std::lock_guard<std::mutex> capturedLock(g_capturedSectionsMutex);
                g_capturedSections.insert(
                    g_capturedSections.end(),
                    std::make_move_iterator(capturedBatch.begin() + adoptedCount),
                    std::make_move_iterator(capturedBatch.end())
                );
            }

            const size_t dirtyTerrainBudget =
                (batchCap > adoptedCount) ? (batchCap - adoptedCount) : 0u;
            const size_t selectedCount = std::min(
                g_dirtySectionKeys.size(),
                dirtyTerrainBudget
            );
            sectionUpdates.reserve(
                dirtyDynamicSpatialKeys.size() + adoptedCount + selectedCount);

            std::unordered_map<uint64_t, size_t> updateIndices;
            updateIndices.reserve(dirtyDynamicSpatialKeys.size() + selectedCount + 1u);

            for(uint64_t dynSpatialKey : dirtyDynamicSpatialKeys)
            {
                const size_t idx = sectionUpdates.size();
                sectionUpdates.emplace_back(
                    dynSpatialKey,
                    CaptureArenaSegment{}
                );
                updateIndices.emplace(dynSpatialKey, idx);
            }

            std::unordered_set<uint64_t> adoptedKeys;
            adoptedKeys.reserve(adoptedCount);
            for(size_t adopted = adoptedCount; adopted-- > 0u;)
            {
                const uint64_t adoptedKey = capturedBatch[adopted].spatialKey;
                if(isDynamicSpatialKey(adoptedKey) ||
                   g_dirtySectionKeys.find(adoptedKey) != g_dirtySectionKeys.end())
                {
                    continue;
                }
                if(!adoptedKeys.insert(adoptedKey).second)
                {
                    continue;
                }
                sectionUpdates.emplace_back(
                    adoptedKey,
                    capturedBatch[adopted].segment
                );
                g_geometryAdoptedSectionTotal += 1u;
            }

            if(!sectionUpdates.empty() && adoptedCount > 0u)
            {
                static bool loggedFirstAdoption = false;
                if(!loggedFirstAdoption)
                {
                    loggedFirstAdoption = true;
                    RTLog(
                        "[RT GEOMETRY] async capture active: adopted " +
                        std::to_string(adoptedCount) +
                        " pre-split section(s) from the capture worker"
                    );
                }
            }

            if(selectedCount > 0u)
            {
                constexpr size_t DIRTY_CANDIDATE_LIMIT = 512u;

                std::vector<std::pair<float, uint64_t>> nearest;
                nearest.reserve(
                    std::min(selectedCount * 4u + 16u, DIRTY_CANDIDATE_LIMIT));

                for(uint64_t sectionKey : g_dirtySectionKeys)
                {
                    if(isDynamicSpatialKey(sectionKey))
                    {
                        continue;
                    }

                    float centerX = 0.0f;
                    float centerY = 0.0f;
                    float centerZ = 0.0f;
                    vramSectionCenterFromSpatialKey(
                        sectionKey,
                        centerX,
                        centerY,
                        centerZ);

                    const float dx = centerX - g_dynamicCaptureCameraX;
                    const float dy = centerY - g_dynamicCaptureCameraY;
                    const float dz = centerZ - g_dynamicCaptureCameraZ;

                    nearest.emplace_back(
                        dx * dx + dy * dy + dz * dz,
                        sectionKey);

                    if(nearest.size() >= DIRTY_CANDIDATE_LIMIT)
                    {
                        break;
                    }
                }

                if(nearest.size() > selectedCount)
                {
                    std::nth_element(
                        nearest.begin(),
                        nearest.begin() + static_cast<std::ptrdiff_t>(selectedCount),
                        nearest.end());
                    nearest.resize(selectedCount);
                }

                std::sort(
                    nearest.begin(),
                    nearest.end(),
                    [](const std::pair<float, uint64_t>& a,
                       const std::pair<float, uint64_t>& b)
                    {
                        return a.first < b.first;
                    });

                for(const auto& nearestEntry : nearest)
                {
                    const size_t updateIndex = sectionUpdates.size();
                    sectionUpdates.emplace_back(
                        nearestEntry.second,
                        CaptureArenaSegment{});
                    updateIndices.emplace(nearestEntry.second, updateIndex);
                }
            }

            const bool allDynamicSections =
                !sectionUpdates.empty() &&
                sectionUpdates.size() == dirtyDynamicSpatialKeys.size();
            if(allDynamicSections)
            {
                for(auto& dynUpdate : sectionUpdates)
                {
                    SectionGeometrySplit split = takeSectionSplitFromPool();
                    geometryCaptureSectionLocked(
                        dynUpdate.first,
                        split,
                        &activeDirtyDynamicClasses);
                    dynUpdate.second = captureArenaCommit(split);
                    returnSectionSplitToPool(std::move(split));
                }
            }
            else
            {
                std::vector<size_t> captureOrder;
                captureOrder.reserve(updateIndices.size());
                for(const auto& updateEntry : updateIndices)
                {
                    captureOrder.push_back(updateEntry.second);
                }
                std::sort(captureOrder.begin(), captureOrder.end());

                // 2026-12-16 Terrain Anti-Starvation Fix: Measure capture lock budget strictly
                // on terrain sections (not dynamic entity capture time) and guarantee >= 4 terrain
                // captures per frame so heavy entity scenes can never starve chunk loading to 0.
                static constexpr bool kTERRAIN_ANTI_STARVATION_OPT = true;
                bool terrainCapTimerStarted = false;
                std::chrono::steady_clock::time_point terrainCapStart{};
                size_t terrainCapturedCount = 0u;
                size_t capturedCount = 0u;
                for(size_t orderIndex = 0u; orderIndex < captureOrder.size(); ++orderIndex)
                {
                    const size_t captureIndex = captureOrder[orderIndex];
                    const bool isDynCap = isDynamicSpatialKey(sectionUpdates[captureIndex].first);
                    if(!isDynCap)
                    {
                        if(kTERRAIN_ANTI_STARVATION_OPT)
                        {
                            if(!terrainCapTimerStarted)
                            {
                                terrainCapTimerStarted = true;
                                terrainCapStart = std::chrono::steady_clock::now();
                            }
                            if(terrainCapturedCount >= 2u)
                            {
                                const double terrainCapElapsedMs =
                                    std::chrono::duration<double, std::milli>(
                                        std::chrono::steady_clock::now() - terrainCapStart
                                    ).count();
                                const double captureLockBudgetMs =
                                    kWorldGeomOrdAndCapR9Opt
                                        ? std::min(SECTION_CAPTURE_LOCK_BUDGET_MS, kSectionCaptureLockBudgetR9Ms)
                                        : SECTION_CAPTURE_LOCK_BUDGET_MS;
                                if(terrainCapElapsedMs >= std::min(sectionRebuildTimeBudgetMs(), captureLockBudgetMs))
                                {
                                    break;
                                }
                            }
                        }
                        else if(orderIndex != 0u)
                        {
                            const double captureElapsedMs =
                                std::chrono::duration<double, std::milli>(
                                    std::chrono::steady_clock::now() - perfL10RebuildStart
                                ).count();
                            const double captureLockBudgetMs =
                                kWorldGeomOrdAndCapR9Opt
                                    ? std::min(SECTION_CAPTURE_LOCK_BUDGET_MS, kSectionCaptureLockBudgetR9Ms)
                                    : SECTION_CAPTURE_LOCK_BUDGET_MS;
                            if(captureElapsedMs >= std::min(sectionRebuildTimeBudgetMs(), captureLockBudgetMs))
                            {
                                break;
                            }
                        }
                    }

                    SectionGeometrySplit split = takeSectionSplitFromPool();

                    geometryCaptureSectionLocked(
                        sectionUpdates[captureIndex].first,
                        split,
                        isDynCap ? &activeDirtyDynamicClasses : nullptr
                    );

                    sectionUpdates[captureIndex].second = captureArenaCommit(split);
                    returnSectionSplitToPool(std::move(split));
                    ++capturedCount;
                    if(!isDynCap)
                    {
                        ++terrainCapturedCount;
                    }
                }

                if(capturedCount < captureOrder.size())
                {
                    sectionUpdates.resize(captureOrder[capturedCount]);

                    g_sectionRebuildInterrupted = true;
                    g_sectionRebuildContinueFrame =
                        g_perfL10FrameSerial + SECTION_REBUILD_CONTINUE_FRAMES;

                    g_worldGeometryDirty.store(
                        !g_dirtySectionKeys.empty(),
                        std::memory_order_release
                    );
                }
            }
            }

        if(!handOnlyDynamic)
        {
            if(forceReset)
            {
                g_dirtySectionKeys.clear();
                g_dirtyDynamicClassKeys.clear();
            }
            else
            {
                for(const auto& update : sectionUpdates)
                {
                    g_dirtySectionKeys.erase(update.first);
                }
            }

            refreshDhLodSpatialSnapshotLocked();

            g_forceSectionASReset = false;
            bool capturedPending = false;
            {
                std::lock_guard<std::mutex> capturedLock(g_capturedSectionsMutex);
                capturedPending =
                    g_capturedSections.size() > g_capturedSectionsHead;
            }
            g_worldGeometryDirty.store(
                !g_dirtySectionKeys.empty() || capturedPending,
                std::memory_order_release
            );
        }
    }

    if(handOnlySkipEmpty)
    {
        return true;
    }

    updateVramGovernor();

    const std::chrono::steady_clock::time_point rtxPreLoopMarkLog =
        std::chrono::steady_clock::now();

    if(g_perfL10FrameSerial % 600u == 0u)
    {
        const uint64_t capturedNow = g_geometryCapturedSectionTotal.load();
        const uint64_t callsNow = g_geometryRebuildCallTotal;
        const uint64_t capturedDelta = capturedNow - g_geometryCountersLastCaptured;
        const uint64_t callsDelta = callsNow - g_geometryCountersLastCalls;
        g_geometryCountersLastCaptured = capturedNow;
        g_geometryCountersLastCalls = callsNow;

        std::ostringstream countersLog;
        countersLog
            << std::fixed << std::setprecision(1)
            << "[RT GEOMETRY] counters: captured=" << capturedNow
            << " adopted=" << g_geometryAdoptedSectionTotal
            << " forceResets=" << g_geometryForceResetCount.load()
            << " rebuildCalls=" << callsNow
            << " fenceDeferred=" << g_geometryFenceDeferredCount
            << " perCall="
            << (callsDelta > 0u
                    ? static_cast<double>(capturedDelta) /
                          static_cast<double>(callsDelta)
                    : 0.0)
            << " cap=" << effectiveSectionRebuildBatchCap()
            << " capPerWake=" << geometryCapturePerWake()
            << " capWakeUs=" << geometryCaptureWakeMicros()
            << " budgetMs=" << sectionRebuildTimeBudgetMs()
            << " maxSectionMs=" << g_geometryMaxSectionMs
            << " preLoopMs=" << g_geometryMaxPreLoopMs
            << " buildLoopMs=" << g_geometryMaxBuildLoopMs
            << " tailMs=" << g_geometryMaxTailMs
            << " poolHit=" << g_sectionMemoryPoolHits
            << " poolMiss=" << g_sectionMemoryPoolMisses
            << " allocCalls=" << g_sectionMemoryAllocateCalls
            << std::fixed << std::setprecision(1)
            << " allocMs=" << g_sectionMemoryAllocateMs
            << " poolKeptMB="
            << (static_cast<double>(g_sectionMemoryPoolKeptBytes) /
                1048576.0)
            << " buildPoolReuse=" << g_sectionBuildPoolReuseCount
            << " buildPoolAlloc=" << g_sectionBuildPoolAllocCount
            << " asCreateN=" << g_sectionASCreateCalls
            << " asRetireN=" << g_sectionASRetireCalls
            << std::fixed << std::setprecision(2)
            << " asCreateMs=" << g_sectionASCreateMs
            << " asRetireMs=" << g_sectionASRetireMs
            << " asSameTris=" << g_sectionASRebuildSameTris
            << " asRefitCand=" << g_sectionASRefitCandidateHits
            << " asRefitHits=" << g_sectionASRefitHits
            << " dynFastHit=" << s_dynFastPathHits
            << " dynFastMiss=" << s_dynFastPathMisses
            << " tInstHit=" << s_terrainInstCacheHits
            << " tInstMiss=" << s_terrainInstCacheMisses
            << std::fixed << std::setprecision(1)
            << std::fixed << std::setprecision(1)
            << " upWaitMs="
            << (g_chunkLockMaxWaitNanos.load(std::memory_order_relaxed) / 1.0e6)
            << " upHoldMs="
            << (g_chunkLockMaxHoldNanos.load(std::memory_order_relaxed) / 1.0e6)
            << " capHoldMs="
            << (g_captureLockMaxHoldNanos.load(std::memory_order_relaxed) / 1.0e6)
            << " capWaitMs="
            << (g_captureLockMaxWaitNanos.load(std::memory_order_relaxed) / 1.0e6)
            // 2026-11-07g：split 池命中与捕获扩容分桶（窗口增量口径）。
            << " spHit=" << g_sectionSplitPoolTakeHits
            << " spMiss=" << g_sectionSplitPoolTakeMisses
            << " spRet=" << g_sectionSplitPoolReturns
            << " spRej=" << g_sectionSplitPoolReturnRejects
            << " spDrop=" << g_sectionSplitPoolReturnDrops
            << " spStarve=" << g_sectionSplitPoolStarveSkips
            << " spSize=" << g_sectionSplitPoolSize
            << " growBk="
            << g_captureGrowBucketCount[0] << "/"
            << g_captureGrowBucketCount[1] << "/"
            << g_captureGrowBucketCount[2] << "/"
            << g_captureGrowBucketCount[3] << "/"
            << g_captureGrowBucketCount[4] << "/"
            << g_captureGrowBucketCount[5] << "/"
            << g_captureGrowBucketCount[6] << "/"
            << g_captureGrowBucketCount[7]
            << " growEmpty=" << g_captureGrowFromEmpty
            << " growSmall=" << g_captureGrowFromSmall
            << " arenaN=" << g_captureArenaSegments
            << " arenaMB="
            << (static_cast<double>(g_captureArenaBytes) / 1048576.0)
            << " arenaRst=" << g_captureArenaResets
            << " arenaSkip=" << g_captureArenaSkipResets
            << " arenaChunks=" << g_captureArenaChunks
            << " arenaStale=" << g_captureArenaStaleSegments;

        {
            std::lock_guard<std::mutex> capturedLock(g_capturedSectionsMutex);
            countersLog << " queued="
            << (g_capturedSections.size() - g_capturedSectionsHead)
            << " lockSkips=" << g_geometryPreLoopLockSkips
            << " lockWaitMs=" << g_geometryMaxPreLoopLockWaitMs
            << " logMs=" << g_geometryMaxCountersLogMs;
        }

        RTLog(countersLog.str());

        // 2026-11-15：**自愈扫描**（默认开，ORION_SECTION_SELFHEAL=0 关）。
        // 动机：用户报告"每局一个固定一区块大小、永不恢复的洞，位置每局不同"。
        // 根因类别是竞态（槽位/退休环/arena），确定性的对症修法需要多轮定位；
        // 但"重建一次该段"对所有这些坏状态都有效（重建会重发槽位 + 重写 BLAS）。
        // 做法：每 60 帧（≈1 s）把游标推进 4 段，把它们重新标脏 ⇒ 以 g_sectionBLAS
        // 的规模（~5000 段）计约 20 分钟内全表轮一遍；对单个 ~5 ms 的重建成本而言
        // 4 段/秒 ≈ 2% 单核占用，可忽略。
        static const uint32_t sSelfHealPerSecond = []
        {
            const char* raw = std::getenv("ORION_SECTION_SELFHEAL_RATE");
            if(raw == nullptr || raw[0] == '\0')
            {
                return 4u;
            }
            const int v = std::atoi(raw);
            return v < 0 ? 0u : static_cast<uint32_t>(v);
        }();

        static bool sSelfHealEnabled = []
        {
            const char* raw = std::getenv("ORION_SECTION_SELFHEAL");
            return raw == nullptr || raw[0] != '0';
        }();

        if(sSelfHealEnabled && sSelfHealPerSecond > 0u && !g_sectionBLAS.empty())
        {
            static size_t sSelfHealPhase = 0u;

            const size_t total = g_sectionBLAS.size();
            const size_t stride = std::max<size_t>(
                1u,
                total / std::max<size_t>(1u, sSelfHealPerSecond));

            std::vector<uint64_t> healKeys;
            healKeys.reserve(sSelfHealPerSecond + 2u);
            size_t index = 0u;

            for(auto it = g_sectionBLAS.begin();
                it != g_sectionBLAS.end();
                ++it, ++index)
            {
                if((index % stride) != sSelfHealPhase)
                {
                    continue;
                }

                // 只重建地形类（opaque/OMM）：实体/粒子每帧都在变，不归这里管。
                const uint64_t classBits =
                    it->second.sectionKey & ~SPATIAL_SECTION_KEY_MASK;

                if(classBits != SECTION_AS_CLASS_OPAQUE &&
                   classBits != SECTION_AS_CLASS_OMM &&
                   classBits != SECTION_AS_CLASS_OMM_LEAVES)
                {
                    continue;
                }

                healKeys.push_back(
                    it->second.sectionKey & SPATIAL_SECTION_KEY_MASK
                );
            }

            sSelfHealPhase = (sSelfHealPhase + 1u) % stride;

            if(!healKeys.empty())
            {
                std::lock_guard<std::timed_mutex> lock(g_chunkMutex);
                size_t healed = 0u;
                for(const uint64_t spatialKey : healKeys)
                {
                    if(g_dirtySectionKeys.insert(spatialKey).second)
                    {
                        ++healed;
                    }
                }
                if(healed > 0u)
                {
                    markWorldGeometryDirty();
                }
            }
        }

        // 2026-11-15：段级转储（ORION_SECTION_DUMP=1）。
        // 目的：定位"固定一区块大小的永久洞"。
        //   若洞里那段出现在本行的 zeroTri 列表（triangleCount==0）⇒ 几何到过
        //     C++，死在下游（捕获/BLAS 构建）；
        //   若整段不在 g_sectionBLAS 里 ⇒ 几何根本没到（Java 侧没发/被去重拦住）。
        // 同时打印 asN（BLAS 表规模）与 dirtyN（待重建脏段数）。
        static const bool sSectionDumpEnabled = []
        {
            const char* raw = std::getenv("ORION_SECTION_DUMP");
            return raw != nullptr && raw[0] == '1';
        }();

        if(sSectionDumpEnabled)
        {
            size_t zeroTriCount = 0u;
            size_t listed = 0u;
            std::string zeroTriList;

            for(const auto& entry : g_sectionBLAS)
            {
                const RTSectionAS& asEntry = entry.second;

                // 只关心地形主类（opaque/OMM），实体/粒子类没有三角数是常态。
                const uint64_t classBits =
                    asEntry.sectionKey & ~SPATIAL_SECTION_KEY_MASK;

                if(classBits != SECTION_AS_CLASS_OPAQUE &&
                   classBits != SECTION_AS_CLASS_OMM &&
                   classBits != SECTION_AS_CLASS_OMM_LEAVES)
                {
                    continue;
                }

                if(asEntry.triangleCount != 0u)
                {
                    continue;
                }

                ++zeroTriCount;

                if(listed < 24u)
                {
                    ++listed;

                    const uint64_t spatialKey =
                        asEntry.sectionKey & SPATIAL_SECTION_KEY_MASK;

                    const int32_t sx = sectionKeyColumnX(spatialKey);
                    const int32_t sz = sectionKeyColumnZ(spatialKey);
                    const int32_t sy =
                        static_cast<int16_t>(
                            (spatialKey >> 44) & 0xFFFFull);

                    zeroTriList += " (" + std::to_string(sx) + "," +
                        std::to_string(sy) + "," +
                        std::to_string(sz) + ")";
                }
            }

            size_t dirtyCount = 0u;

            {
                std::lock_guard<std::timed_mutex> lock(g_chunkMutex);
                dirtyCount = g_dirtySectionKeys.size();
            }

            RTLogFlushed(
                "[SECTION DUMP] asN=" + std::to_string(g_sectionBLAS.size()) +
                " zeroTri=" + std::to_string(zeroTriCount) +
                " dirtyN=" + std::to_string(dirtyCount) +
                " zeroTriList(first " + std::to_string(listed) + "):" +
                (zeroTriList.empty() ? std::string(" <none>") : zeroTriList));
        }

        logNativeMemoryReport();

        logVramGovernor();

        g_geometryMaxSectionMs = 0.0;
        g_geometryMaxPreLoopMs = 0.0;
    g_geometryMaxPreLoopLockWaitMs = 0.0;
    g_geometryMaxCountersLogMs = 0.0;
        g_geometryMaxBuildLoopMs = 0.0;
        g_geometryMaxTailMs = 0.0;
        g_sectionMemoryPoolHits = 0u;
        g_sectionMemoryPoolMisses = 0u;
        g_sectionMemoryAllocateCalls = 0u;
        g_sectionMemoryAllocateMs = 0.0;
        g_sectionASCreateCalls = 0u;
        g_sectionASRetireCalls = 0u;
        g_sectionASCreateMs = 0.0;
        g_sectionASRetireMs = 0.0;
        g_sectionASRebuildSameTris = 0u;
        g_sectionASRefitCandidateHits = 0u;
        g_sectionASRefitHits = 0u;
        g_chunkLockMaxWaitNanos.store(0u, std::memory_order_relaxed);
        g_chunkLockMaxHoldNanos.store(0u, std::memory_order_relaxed);
        g_captureLockMaxHoldNanos.store(0u, std::memory_order_relaxed);
        g_captureLockMaxWaitNanos.store(0u, std::memory_order_relaxed);
        g_sectionSplitPoolTakeHits = 0u;
        g_sectionSplitPoolTakeMisses = 0u;
        g_sectionSplitPoolReturns = 0u;
        g_sectionSplitPoolReturnRejects = 0u;
        g_sectionSplitPoolReturnDrops = 0u;
        g_sectionSplitPoolStarveSkips = 0u;
        for(size_t growBucket = 0u; growBucket < 8u; ++growBucket)
        {
            g_captureGrowBucketCount[growBucket] = 0u;
            g_captureGrowBucketBytes[growBucket] = 0u;
        }
        g_captureGrowFromEmpty = 0u;
        g_captureGrowFromSmall = 0u;
        g_captureArenaSegments = 0u;
        g_captureArenaBytes = 0u;
        g_captureArenaResets = 0u;
        g_captureArenaSkipResets = 0u;
        g_captureArenaStaleSegments = 0u;
    }


    const std::chrono::steady_clock::time_point rtxPreLoopMarkMid =
        std::chrono::steady_clock::now();

    {
        const double countersLogMs =
            std::chrono::duration<double, std::milli>(
                rtxPreLoopMarkMid - rtxPreLoopMarkLog).count();

        if(countersLogMs > g_geometryMaxCountersLogMs)
        {
            g_geometryMaxCountersLogMs = countersLogMs;
        }
    }

    if(
        !forceReset &&
        sectionUpdates.empty()
    )
    {
        const double rtxEmptyTotalMs =
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() -
                perfL10RebuildStart
            ).count();

        if(rtxEmptyTotalMs >= 15.0)
        {
            RTLog(
                "[RT GEOMETRY SLOW] frame=" +
                std::to_string(g_perfL10FrameSerial) +
                " total=" + std::to_string(rtxEmptyTotalMs) +
                " sections=0 empty=1");
        }

        return true;
    }

    if(!getDestroyAccelerationStructure())
    {
        throw std::runtime_error(
            "vkDestroyAccelerationStructureKHR unavailable"
        );
    }

    const uint32_t previousRetirementSlot =
        g_currentRetirementSlot;

    g_currentRetirementSlot =
        acquireRetirementSlot();

    g_sectionRetirement =
        &g_sectionRetirementRing[g_currentRetirementSlot];

    g_sectionRetirement->fencePending =
        false;

    g_sectionRetirement->deferredBuild =
        std::move(g_deferredSectionBuild);

    g_deferredSectionBuild = {};

    g_sectionRetirement->occupied =
        true;


    if(forceReset)
    {
        retireAllRegionBLASes();

        for(auto& entry : g_sectionBLAS)
        {
            retireSectionAS(
                entry.second
            );
        }


        g_sectionBLAS.clear();
        ++g_terrainBlasMutationSerial;
        g_sectionBlasTopologyVersion.fetch_add(1u, std::memory_order_relaxed);
        s_trackedDynamicBlasKeys.clear();
        s_trackedDynamicBlasValid = false;
        s_cachedOrderedTerrainValid = false;
        s_cachedTerrainInstancesValid = false;
        s_orderedSectionKeys.clear();
        s_pendingOrderedErasedTerrainKeys.clear();
        s_pendingOrderedUpsertedTerrainKeys.clear();
        s_pendingOrderedNeedsLodRescan = false;
    }


    uint32_t removedSectionCount = 0;
    uint32_t rebuiltSectionCount = 0;
    uint64_t rebuiltOpaqueTriangleCount = 0;
    uint64_t rebuiltOmmTriangleCount = 0;
    uint64_t rebuiltAlphaTriangleCount = 0;
    uint64_t rebuiltWaterTriangleCount = 0;
    uint64_t rebuiltParticleTriangleCount = 0;

    static std::vector<RTSectionAS*> sectionsNeedingBuild;
    sectionsNeedingBuild.clear();

    sectionsNeedingBuild.reserve(
        sectionUpdates.size() * 7u
    );

    g_sectionBLAS.reserve(
        g_sectionBLAS.size() + sectionUpdates.size() * 7u
    );


    struct PendingSectionUpload
    {
        RTSectionAS* section = nullptr;
        // 2026-11-07i：数据来自 capture arena（稳定地址），不再指向 split。
        std::span<const Vertex> vertices;
        VkDeviceSize stagingOffset = 0;
        std::span<const float> motion;
        std::span<const SectionVertex> packed;
        VkDeviceSize stagingVertexBytes = 0;
        VkDeviceSize stagingMotionOffset = 0;
        VkDeviceSize stagingMotionBytes = 0;
        bool activeTrimUpload = false;
    };


    // 2026-11-07k：跨帧复用。rebuildWorldGeometry 只在渲染线程调用，
    // 每帧 clear() 保留容量 —— 段数到 5500 时这几个容器原本每帧都要
    // malloc/free 一次（几十~几百 KB），还要吃一次首次触碰的缺页。
    static std::vector<PendingSectionUpload> pendingUploads;
    pendingUploads.clear();

    pendingUploads.reserve(
        sectionUpdates.size() * 7u
    );


    VkDeviceSize totalStagingBytes = 0;


    VkDeviceSize maxBLASScratchSize = 0;


    const double sectionRebuildBudgetMs = sectionRebuildTimeBudgetMs();


    std::chrono::steady_clock::time_point previousSectionStart{};
    bool previousSectionTimingArmed = false;

    const std::chrono::steady_clock::time_point perfL10BuildLoopStart =
        std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point perfL10AfterBuildLoop =
        perfL10BuildLoopStart;

    const auto rebuildElapsedMsNow =
        [&]() -> double
        {
            return std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - perfL10RebuildStart
            ).count();
        };

    const auto requeueSectionsFrom =
        [&](size_t fromIndex)
        {
            {
                std::lock_guard<std::timed_mutex> lock(g_chunkMutex);
                for(size_t pending = fromIndex;
                    pending < sectionUpdates.size();
                    ++pending)
                {
                    const uint64_t reqSpatial = sectionUpdates[pending].first;
                    g_dirtySectionKeys.insert(reqSpatial);
                    if(isDynamicSpatialKey(reqSpatial))
                    {
                        for(uint64_t dk : activeDirtyDynamicClasses)
                        {
                            if((dk & SPATIAL_SECTION_KEY_MASK) == reqSpatial)
                            {
                                g_dirtyDynamicClassKeys.insert(dk);
                            }
                        }
                    }
                }
                g_worldGeometryDirty.store(
                    !g_dirtySectionKeys.empty(),
                    std::memory_order_release
                );
            }
            g_sectionRebuildInterrupted = true;
            g_sectionRebuildContinueFrame =
                g_perfL10FrameSerial + SECTION_REBUILD_CONTINUE_FRAMES;
            g_sectionRebuildBatchCap = std::max<size_t>(
                8u,
                g_sectionRebuildBatchCap / 2u
            );
        };

    // 2026-11-26 (Batch AB) + 2026-12-13 (R9-4): Per-frame & distance OMM GPU budget gate.
    // Beyond 32 blocks (R9-4, previously 48) or when a section/frame exceeds budget, cutout
    // geometry builds immediately via the clean anyHit fallback (no mid-section requeue).
    // 回退：置 kOmmBudgetR9Opt = false 恢复 48m / 2次 / 256KB。
    constexpr bool kOmmBudgetR9Opt = true;
    constexpr float kOmmMaxDistanceBlocks = kOmmBudgetR9Opt ? 32.0f : 48.0f;
    constexpr float kOmmMaxDistanceSq = kOmmMaxDistanceBlocks * kOmmMaxDistanceBlocks;
    constexpr uint32_t kMaxOmmBuildsPerFrame = kOmmBudgetR9Opt ? 1u : 2u;
    constexpr size_t kMaxOmmBytesPerFrame = kOmmBudgetR9Opt ? (128u * 1024u) : (256u * 1024u);
    constexpr size_t kMaxSingleSectionOmmBytes = 512u * 1024u;
    // 2026-12-13 R8-5: 高频翻动区块 OMM 防抖（30 帧内重复重建的热区暂走安全 anyHit，
    // 消除静态视角下 0.20~0.35 ms 的 GPU gOmm 反复构筑）。回退：置 false。
    constexpr bool kOmmHotSectionDebounceOpt = true;
    constexpr uint64_t kOmmHotDebounceWindowFrames = 30u;
    static std::unordered_map<uint64_t, uint64_t> s_ommSectionLastRebuildFrame;
    if(forceReset || s_ommSectionLastRebuildFrame.size() > 8192u)
    {
        s_ommSectionLastRebuildFrame.clear();
    }

    const CameraUBO* ommCamUbo =
        g_cameraUboMapped != nullptr
            ? static_cast<const CameraUBO*>(g_cameraUboMapped)
            : nullptr;

    uint32_t ommSectionsCreatedThisFrame = 0u;
    size_t ommBytesCreatedThisFrame = 0u;
    double ommMsThisFrame = 0.0;

    static const double sOmmMsPerFrameCap = []
    {
        const char* raw = std::getenv("ORION_OMM_MS_PER_FRAME");

        if(raw == nullptr || raw[0] == '\0')
        {
            return 3.0;
        }

        const double parsed = std::atof(raw);

        return parsed < 0.0 ? 0.0 : parsed;
    }();

    uint64_t ommFallbackAnyHitThisFrame = 0u;

    // 2026-11-12：build loop 的"class 调用总和"，用来把 bld 拆成
    // 骨架（update 循环本身）与 class（rebuildGeometryClass × 7）两部分。
    double bldClassSumMs = 0.0;
    uint64_t bldClassCalls = 0u;
    uint64_t bldUpdateCount = 0u;

    // 2026-12-16 Terrain Anti-Starvation Fix: Separate terrain build time & staging bytes
    // from dynamic entity uploads so heavy entity staging (>6MB) never requeues all terrain chunks.
    static constexpr bool kTERRAIN_BUILD_ANTI_STARVE_OPT = true;
    bool terrainBuildTimerStarted = false;
    std::chrono::steady_clock::time_point terrainBuildStart{};
    VkDeviceSize terrainStagingBaseBytes = 0u;
    size_t terrainBuiltCount = 0u;

    for(size_t sectionUpdateIndex = 0u;
        sectionUpdateIndex < sectionUpdates.size();
        ++sectionUpdateIndex)
    {
        {
            const std::chrono::steady_clock::time_point sectionNow =
                std::chrono::steady_clock::now();

            if(sectionUpdateIndex == 0u)
            {
                const double preLoopMs =
                    std::chrono::duration<double, std::milli>(
                        sectionNow - perfL10RebuildStart
                    ).count();

                if(preLoopMs > g_geometryMaxPreLoopMs)
                {
                    g_geometryMaxPreLoopMs = preLoopMs;
                }
            }

            if(previousSectionTimingArmed)
            {
                const double previousSectionMs =
                    std::chrono::duration<double, std::milli>(
                        sectionNow - previousSectionStart
                    ).count();

                if(previousSectionMs > g_geometryMaxSectionMs)
                {
                    g_geometryMaxSectionMs = previousSectionMs;
                }
            }

            previousSectionStart = sectionNow;
            previousSectionTimingArmed = true;
        }

        auto& update = sectionUpdates[sectionUpdateIndex];

        // 2026-11-07j：arena 代际校验。段所在的内存块若已被复位后的新段覆盖，
        // 顶点数据就不是本段的 —— 继续 build 会得到一片错位/空白的几何
        // （外部表现就是"某个方向整片没有几何"）。这里直接跳过并重新标脏。
        if(update.second.arenaEpoch != 0u &&
           update.second.arenaEpoch != g_captureArenaEpoch)
        {
            ++g_captureArenaStaleSegments;

            {
                std::lock_guard<std::timed_mutex> lock(g_chunkMutex);
                g_dirtySectionKeys.insert(update.first);
            }

            continue;
        }

        if(sectionUpdateIndex != 0u && g_asBuilt && !forceReset &&
           !isDynamicSpatialKey(update.first))
        {
            constexpr VkDeviceSize kMaxStagingBytesPerFrame = 6ull * 1024ull * 1024ull;
            if(kTERRAIN_BUILD_ANTI_STARVE_OPT)
            {
                if(!terrainBuildTimerStarted)
                {
                    terrainBuildTimerStarted = true;
                    terrainBuildStart = std::chrono::steady_clock::now();
                    terrainStagingBaseBytes = totalStagingBytes;
                }
                const VkDeviceSize terrainStagingBytes =
                    (totalStagingBytes >= terrainStagingBaseBytes)
                        ? (totalStagingBytes - terrainStagingBaseBytes)
                        : 0u;
                const double terrainElapsedMs =
                    std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - terrainBuildStart
                    ).count();
                if(terrainBuiltCount >= 4u &&
                   (terrainElapsedMs >= sectionRebuildBudgetMs ||
                    terrainStagingBytes >= kMaxStagingBytesPerFrame))
                {
                    requeueSectionsFrom(sectionUpdateIndex);
                    break;
                }
                ++terrainBuiltCount;
            }
            else
            {
                const double rebuildElapsedMs =
                    std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - perfL10RebuildStart
                    ).count();
                if(rebuildElapsedMs >= sectionRebuildBudgetMs ||
                   totalStagingBytes >= kMaxStagingBytesPerFrame)
                {
                    requeueSectionsFrom(sectionUpdateIndex);
                    break;
                }
            }
        }

        ++bldUpdateCount;

        const uint64_t spatialSectionKey =
            update.first;

        auto rebuildGeometryClass =
            [&]
            (
                uint64_t classKey,
                std::span<const Vertex> vertices,
                bool opaqueGeometry,
                const OmmCutoutInput* ommInput,
                std::span<const float> vertexMotion,
                std::span<const SectionVertex> packedVertices
            )
            {
                if(vramGovernorMode() >= 2 &&
                   g_vramGovernor.over &&
                   g_nonResidentSections.count(
                       classKey & SPATIAL_SECTION_KEY_MASK) != 0u)
                {
                    return;
                }

                uint32_t previousTriangleCount = 0u;
                uint32_t previousCapacityTriangleCount = 0u;
                uint32_t previousActiveTriangleCount = 0u;
                uint32_t previousMotionFloats = 0u;
                VkDeviceSize previousVertexBytes = 0u;
                VkDeviceSize previousUpdateScratchSize = 0u;
                bool previousHadOpacityMicromap = false;
                bool previousRefitCapable = false;
                bool hadPreviousSection = false;

                if(auto old = g_sectionBLAS.find(classKey);
                   old != g_sectionBLAS.end())
                {
                    previousTriangleCount = old->second.triangleCount;
                    previousCapacityTriangleCount = old->second.capacityTriangleCount;
                    previousActiveTriangleCount = old->second.activeTriangleCount;
                    previousMotionFloats = old->second.vertexMotionFloats;
                    previousVertexBytes = old->second.vertexBytes;
                    previousUpdateScratchSize = old->second.updateScratchSize;
                    previousHadOpacityMicromap = old->second.hasOpacityMicromap;
                    previousRefitCapable = old->second.refitCapable;
                    hadPreviousSection = true;
                }

                const auto retirePreviousSection =
                    [&]()
                    {
                        if(!hadPreviousSection)
                        {
                            return;
                        }

                        auto old = g_sectionBLAS.find(classKey);

                        if(old == g_sectionBLAS.end())
                        {
                            return;
                        }

                        const std::chrono::steady_clock::time_point retireStart =
                            std::chrono::steady_clock::now();

                        retireSectionAS(old->second);

                        g_sectionASRetireMs +=
                            std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - retireStart
                            ).count();
                        ++g_sectionASRetireCalls;

                        if(isDynamicSpatialKey(classKey))
                        {
                            s_trackedDynamicBlasKeys.erase(classKey);
                        }
                        else
                        {
                            ++g_terrainBlasMutationSerial;
                            ++s_trackedOrderedBlasSerial;
                            s_pendingOrderedUpsertedTerrainKeys.erase(classKey);
                            s_pendingOrderedErasedTerrainKeys.insert(classKey);
                            if(isLodBlasSectionKey(classKey))
                            {
                                s_pendingOrderedNeedsLodRescan = true;
                            }
                        }
                        g_sectionBLAS.erase(old);
                        g_sectionBlasTopologyVersion.fetch_add(1u, std::memory_order_relaxed);
                        hadPreviousSection = false;
                    };

                g_nonResidentSections.erase(
                    classKey & SPATIAL_SECTION_KEY_MASK
                );

                if(vertices.empty())
                {
                    retirePreviousSection();
                    return;
                }

                if(hadPreviousSection)
                {
                    const bool newIndexedGeometry =
                        sectionUsesIndexedGeometry(classKey, vertices.size());

                    const uint32_t newTriangleCount =
                        newIndexedGeometry
                            ? static_cast<uint32_t>((vertices.size() / 4u) * 2u)
                            : static_cast<uint32_t>(vertices.size() / 3u);

                    if(newTriangleCount == previousTriangleCount)
                    {
                        ++g_sectionASRebuildSameTris;

                        if(!previousHadOpacityMicromap)
                        {
                            ++g_sectionASRefitCandidateHits;
                        }
                    }
                }

                if(hadPreviousSection &&
                   previousRefitCapable &&
                   previousUpdateScratchSize != 0u &&
                   sectionBLASRefitEnabled())
                {
                    const bool newIndexedGeometry =
                        sectionUsesIndexedGeometry(classKey, vertices.size());

                    const uint32_t newTriangleCount =
                        newIndexedGeometry
                            ? static_cast<uint32_t>((vertices.size() / 4u) * 2u)
                            : static_cast<uint32_t>(vertices.size() / 3u);

                    const bool newHasMotion = !vertexMotion.empty();
                    const bool previousHasMotion = (previousMotionFloats != 0u);

                    const uint32_t newMotionFloats =
                        newHasMotion
                            ? static_cast<uint32_t>(vertices.size() * 3u)
                            : 0u;

                    const VkDeviceSize newVertexStride =
                        static_cast<VkDeviceSize>(
                            sectionUsesPackedVertices(
                                classKey,
                                newIndexedGeometry,
                                vertices.size())
                                ? sizeof(SectionVertex)
                                : sizeof(Vertex));

                    VkDeviceSize newVertexBytes =
                        static_cast<VkDeviceSize>(vertices.size()) *
                        newVertexStride;

                    if(newMotionFloats != 0u)
                    {
                        newVertexBytes +=
                            static_cast<VkDeviceSize>(newMotionFloats) *
                            sizeof(float);
                    }

                    const bool dynamicBucketMatch =
                        isDynamicBlasClass(classKey) &&
                        !opaqueGeometry &&
                        !newIndexedGeometry &&
                        !previousHadOpacityMicromap &&
                        previousCapacityTriangleCount > 0u &&
                        newTriangleCount <= previousCapacityTriangleCount &&
                        (previousCapacityTriangleCount <= 1024u ||
                         newTriangleCount * 8u >= previousCapacityTriangleCount) &&
                        (newHasMotion == previousHasMotion);

                    const bool exactStaticMatch =
                        newTriangleCount == previousTriangleCount &&
                        newVertexBytes == previousVertexBytes &&
                        newMotionFloats == previousMotionFloats &&
                        !previousHadOpacityMicromap;

                    if(dynamicBucketMatch || exactStaticMatch)
                    {
                        auto refitEntry = g_sectionBLAS.find(classKey);

                        if(refitEntry != g_sectionBLAS.end())
                        {
                            if(!isDynamicSpatialKey(classKey))
                            {
                                ++g_terrainBlasMutationSerial;
                                ++s_trackedOrderedBlasSerial;
                                s_pendingOrderedErasedTerrainKeys.erase(classKey);
                                s_pendingOrderedUpsertedTerrainKeys.insert(classKey);
                            }
                            RTSectionAS& refitSection = refitEntry->second;

                            if(dynamicBucketMatch)
                            {
                                bool needInPlaceBuild = false;
                                // 2026-12-16 Single-Digit FPS Fix: When ANY triangles are added/removed in a
                                // dynamic entity/particle bucket, vertex indices shift across unrelated entities.
                                // Refitting (MODE_UPDATE) after index shifts explodes BVH internal AABBs across the
                                // entire map, slowing all RT rays 8x-20x. Force MODE_BUILD on any count change,
                                // on large dynamic buckets (>2048 tris), or every 8 frames (false = rollback).
                                static constexpr bool kDYN_BLAS_REFIT_SAFE_BUILD = true;
                                // 2026-12-21 高压城区无损优化：三角形数不变（无顶点索引错位）且未满
                                // 8 帧定期重建时，将每帧无条件 MODE_BUILD 的大桶阈值从 2048 提到 8192，
                                // 保留三角形增减即刻 BUILD 与 8 帧周期 BUILD 防 AABB 膨胀。回退：置 false。
                                static constexpr bool kDYN_BLAS_REFIT_LARGE_BUCKET_OPT = true;
                                constexpr uint32_t kDynRefitUncondBuildTriCap =
                                    kDYN_BLAS_REFIT_LARGE_BUCKET_OPT ? 8192u : 2048u;
                                const bool isAggDynamicClass =
                                    isEntityRtLayerKey(classKey) ||
                                    classKey == PARTICLE_RT_LAYER_KEY;
                                if(refitSection.hasDynamicRing)
                                {
                                    const uint32_t prevSlot = refitSection.activeDynamicSlot;
                                    const uint32_t nextSlot =
                                        (prevSlot + 1u) % DYNAMIC_BLAS_RING_SLOTS;
                                    refitSection.refitSrcDynamicSlot = prevSlot;
                                    refitSection.activeDynamicSlot = nextSlot;
                                    syncSectionActiveDynamicSlot(refitSection);

                                    const uint32_t prevActive = refitSection.activeTriangleCount;
                                    const uint32_t triDelta =
                                        (newTriangleCount >= prevActive)
                                            ? (newTriangleCount - prevActive)
                                            : (prevActive - newTriangleCount);
                                    if(kDYN_BLAS_REFIT_SAFE_BUILD && isAggDynamicClass)
                                    {
                                        needInPlaceBuild =
                                            !refitSection.dynamicRing[prevSlot].everBuilt ||
                                            (newTriangleCount != prevActive) ||
                                            (newTriangleCount > kDynRefitUncondBuildTriCap) ||
                                            (refitSection.refitGeneration >= 8u);
                                    }
                                    else
                                    {
                                        needInPlaceBuild =
                                            !refitSection.dynamicRing[prevSlot].everBuilt ||
                                            (refitSection.refitGeneration >= 64u) ||
                                            (triDelta * 4u > std::max(prevActive, 16u));
                                    }
                                }
                                else
                                {
                                    const uint32_t prevActive = refitSection.activeTriangleCount;
                                    const uint32_t triDelta =
                                        (newTriangleCount >= prevActive)
                                            ? (newTriangleCount - prevActive)
                                            : (prevActive - newTriangleCount);
                                    if(kDYN_BLAS_REFIT_SAFE_BUILD && isAggDynamicClass)
                                    {
                                        needInPlaceBuild =
                                            (newTriangleCount != prevActive) ||
                                            (newTriangleCount > kDynRefitUncondBuildTriCap) ||
                                            (refitSection.refitGeneration >= 8u);
                                    }
                                    else
                                    {
                                        needInPlaceBuild =
                                            (refitSection.refitGeneration >= 64u) ||
                                            (triDelta * 4u > std::max(prevActive, 16u));
                                    }
                                }

                                if(needInPlaceBuild)
                                {
                                    refitSection.pendingRefit = false;
                                    refitSection.pendingInPlaceRebuild = true;
                                    refitSection.refitGeneration = 0u;
                                }
                                else
                                {
                                    refitSection.pendingRefit = true;
                                    refitSection.pendingInPlaceRebuild = false;
                                    ++refitSection.refitGeneration;
                                }
                                const bool wasZeroTri = (refitSection.activeTriangleCount == 0u);
                                const bool nowZeroTri = (newTriangleCount == 0u);
                                refitSection.activeTriangleCount = newTriangleCount;
                                if(wasZeroTri != nowZeroTri)
                                {
                                    g_sectionBlasTopologyVersion.fetch_add(1u, std::memory_order_relaxed);
                                }
                            }
                            else
                            {
                                refitSection.pendingRefit = true;
                                refitSection.pendingInPlaceRebuild = false;
                                refitSection.contentSerial = nextSectionContentSerial();
                            }
                            sectionsNeedingBuild.push_back(&refitSection);

                            const bool directRingWrite =
                                refitSection.hasDynamicRing &&
                                refitSection.dynamicRing[refitSection.activeDynamicSlot].vertexMapped != nullptr;

                            if(directRingWrite)
                            {
                                writeDynamicRingVerticesDirect(
                                    refitSection,
                                    refitSection.dynamicRing[refitSection.activeDynamicSlot],
                                    vertices,
                                    vertexMotion,
                                    refitSection.pendingInPlaceRebuild);
                            }
                            else
                            {
                                constexpr VkDeviceSize STAGING_ALIGNMENT = 16;

                                if(totalStagingBytes >
                                   std::numeric_limits<VkDeviceSize>::max() -
                                       (STAGING_ALIGNMENT - 1))
                                {
                                    throw std::runtime_error(
                                        "Section refit staging offset overflow");
                                }

                                const VkDeviceSize stagingOffset =
                                    (totalStagingBytes + STAGING_ALIGNMENT - 1) &
                                    ~(STAGING_ALIGNMENT - 1);

                                const bool activeTrim =
                                    kDYN_BLAS_ACTIVE_UPLOAD_OPT &&
                                    isDynamicBlasClass(classKey) &&
                                    !refitSection.packedSectionVertices &&
                                    !refitSection.indexedGeometry &&
                                    refitSection.capacityTriangleCount > 0u &&
                                    !vertices.empty();

                                if(activeTrim)
                                {
                                    const VkDeviceSize activeVtxBytes =
                                        static_cast<VkDeviceSize>(vertices.size()) *
                                        static_cast<VkDeviceSize>(refitSection.vertexStride);
                                    const VkDeviceSize maxMotTail =
                                        (refitSection.vertexMotionFloats != 0u &&
                                         refitSection.vertexBytes > refitSection.vertexMotionOffset)
                                            ? (refitSection.vertexBytes - refitSection.vertexMotionOffset)
                                            : 0u;
                                    const VkDeviceSize activeMotBytes =
                                        (maxMotTail > 0u)
                                            ? std::min(
                                                  maxMotTail,
                                                  static_cast<VkDeviceSize>(vertices.size()) *
                                                      3u * sizeof(float))
                                            : 0u;
                                    const VkDeviceSize motOff =
                                        (stagingOffset + activeVtxBytes + STAGING_ALIGNMENT - 1) &
                                        ~(STAGING_ALIGNMENT - 1);
                                    const VkDeviceSize nextTotal =
                                        (activeMotBytes > 0u)
                                            ? (motOff + activeMotBytes)
                                            : (stagingOffset + activeVtxBytes);

                                    pendingUploads.push_back(
                                        { &refitSection, vertices, stagingOffset,
                                          vertexMotion, packedVertices,
                                          activeVtxBytes, motOff, activeMotBytes, true }
                                    );
                                    totalStagingBytes = nextTotal;
                                }
                                else
                                {
                                    if(stagingOffset >
                                       std::numeric_limits<VkDeviceSize>::max() -
                                           refitSection.vertexBytes)
                                    {
                                        throw std::runtime_error(
                                            "Section refit staging size overflow");
                                    }

                                    pendingUploads.push_back(
                                        { &refitSection, vertices, stagingOffset,
                                          vertexMotion, packedVertices,
                                          refitSection.vertexBytes, 0u, 0u, false }
                                    );
                                    totalStagingBytes =
                                        stagingOffset + refitSection.vertexBytes;
                                }
                            }

                            const bool canUseUpdateScratch =
                                refitSection.pendingRefit &&
                                (!refitSection.hasDynamicRing
                                     ? (!kDYN_BLAS_ACTIVE_UPLOAD_OPT ||
                                        !isDynamicBlasClass(classKey) ||
                                        refitSection.lastBuiltPrimitiveCount == refitSection.activeTriangleCount)
                                     : (refitSection.dynamicRing[refitSection.refitSrcDynamicSlot].everBuilt &&
                                        (!kDYN_BLAS_ACTIVE_UPLOAD_OPT ||
                                         refitSection.dynamicRing[refitSection.refitSrcDynamicSlot].builtPrimitiveCount ==
                                             refitSection.activeTriangleCount)));
                            const VkDeviceSize scratchNeeded =
                                canUseUpdateScratch
                                    ? refitSection.updateScratchSize
                                    : refitSection.buildScratchSize;
                            maxBLASScratchSize = std::max(
                                maxBLASScratchSize,
                                scratchNeeded
                            );

                            if(opaqueGeometry)
                            {
                                rebuiltOpaqueTriangleCount +=
                                    refitSection.activeTriangleCount;
                            }
                            else if(
                                (classKey & ~SPATIAL_SECTION_KEY_MASK) ==
                                SECTION_AS_CLASS_WATER
                            )
                            {
                                rebuiltWaterTriangleCount +=
                                    refitSection.activeTriangleCount;
                            }

                            ++g_sectionASRefitHits;
                            return;
                        }
                    }
                }

                retirePreviousSection();

                RTSectionAS newSection{};
                try
                {
                    const std::chrono::steady_clock::time_point createStart =
                        std::chrono::steady_clock::now();

                    const bool dynamicRefitClass =
                        isDynamicBlasClass(classKey) || !vertexMotion.empty();
                    const bool allowBlasRefit =
                        sectionBLASRefitEnabled() && dynamicRefitClass;

                    const VkDeviceSize scratchSize =
                        createSectionBLAS(
                            newSection,
                            classKey,
                            vertices,
                            opaqueGeometry,
                            ommInput,
                            vertexMotion,
                            allowBlasRefit
                        );

                    g_sectionASCreateMs +=
                        std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - createStart
                        ).count();
                    ++g_sectionASCreateCalls;

                    auto insertResult =
                        g_sectionBLAS.emplace(
                            classKey,
                            std::move(newSection)
                        );
                    if(!insertResult.second)
                    {
                        throw std::runtime_error("duplicate Section BLAS key");
                    }
                    g_sectionBlasTopologyVersion.fetch_add(1u, std::memory_order_relaxed);

                    if(isDynamicSpatialKey(classKey))
                    {
                        s_trackedDynamicBlasKeys.insert(classKey);
                    }
                    else
                    {
                        ++g_terrainBlasMutationSerial;
                        ++s_trackedOrderedBlasSerial;
                        s_pendingOrderedErasedTerrainKeys.erase(classKey);
                        s_pendingOrderedUpsertedTerrainKeys.insert(classKey);
                        if(isLodBlasSectionKey(classKey))
                        {
                            s_pendingOrderedNeedsLodRescan = true;
                        }
                    }

                    RTSectionAS& insertedSection =
                        insertResult.first->second;
                    newSection = {};
                    sectionsNeedingBuild.push_back(&insertedSection);

                    const bool directCreateRingWrite =
                        insertedSection.hasDynamicRing &&
                        insertedSection.dynamicRing[insertedSection.activeDynamicSlot].vertexMapped != nullptr;

                    if(directCreateRingWrite)
                    {
                        writeDynamicRingVerticesDirect(
                            insertedSection,
                            insertedSection.dynamicRing[insertedSection.activeDynamicSlot],
                            vertices,
                            vertexMotion,
                            true);
                    }
                    else
                    {
                        constexpr VkDeviceSize STAGING_ALIGNMENT = 16;
                        if(totalStagingBytes >
                           std::numeric_limits<VkDeviceSize>::max() -
                               (STAGING_ALIGNMENT - 1))
                        {
                            throw std::runtime_error("Section staging offset overflow");
                        }

                        const VkDeviceSize stagingOffset =
                            (totalStagingBytes + STAGING_ALIGNMENT - 1) &
                            ~(STAGING_ALIGNMENT - 1);
                        const bool activeTrimCreate =
                            kDYN_BLAS_ACTIVE_UPLOAD_OPT &&
                            isDynamicBlasClass(classKey) &&
                            !insertedSection.packedSectionVertices &&
                            !insertedSection.indexedGeometry &&
                            insertedSection.capacityTriangleCount > 0u &&
                            !vertices.empty();

                        if(activeTrimCreate)
                        {
                            const VkDeviceSize activeVtxBytes =
                                static_cast<VkDeviceSize>(vertices.size()) *
                                static_cast<VkDeviceSize>(insertedSection.vertexStride);
                            const VkDeviceSize maxMotTail =
                                (insertedSection.vertexMotionFloats != 0u &&
                                 insertedSection.vertexBytes > insertedSection.vertexMotionOffset)
                                    ? (insertedSection.vertexBytes - insertedSection.vertexMotionOffset)
                                    : 0u;
                            const VkDeviceSize activeMotBytes =
                                (maxMotTail > 0u)
                                    ? std::min(
                                          maxMotTail,
                                          static_cast<VkDeviceSize>(vertices.size()) *
                                              3u * sizeof(float))
                                    : 0u;
                            const VkDeviceSize motOff =
                                (stagingOffset + activeVtxBytes + STAGING_ALIGNMENT - 1) &
                                ~(STAGING_ALIGNMENT - 1);
                            const VkDeviceSize nextTotal =
                                (activeMotBytes > 0u)
                                    ? (motOff + activeMotBytes)
                                    : (stagingOffset + activeVtxBytes);

                            pendingUploads.push_back(
                                { &insertedSection, vertices, stagingOffset,
                                  vertexMotion, packedVertices,
                                  activeVtxBytes, motOff, activeMotBytes, true }
                            );
                            totalStagingBytes = nextTotal;
                        }
                        else
                        {
                            if(stagingOffset >
                               std::numeric_limits<VkDeviceSize>::max() -
                                   insertedSection.vertexBytes)
                            {
                                throw std::runtime_error("Section staging size overflow");
                            }

                            pendingUploads.push_back(
                                { &insertedSection, vertices, stagingOffset,
                                  vertexMotion, packedVertices,
                                  insertedSection.vertexBytes, 0u, 0u, false }
                            );
                            totalStagingBytes =
                                stagingOffset + insertedSection.vertexBytes;
                        }
                    }
                    maxBLASScratchSize = std::max(
                        maxBLASScratchSize,
                        scratchSize
                    );
                    if(opaqueGeometry)
                    {
                        rebuiltOpaqueTriangleCount +=
                            insertedSection.triangleCount;
                    }
                    else if(insertedSection.hasOpacityMicromap)
                    {
                        rebuiltOmmTriangleCount +=
                            insertedSection.triangleCount;
                    }
                    else if(
                        (classKey & ~SPATIAL_SECTION_KEY_MASK) ==
                        SECTION_AS_CLASS_WATER
                    )
                    {
                        rebuiltWaterTriangleCount +=
                            insertedSection.triangleCount;
                    }
                    else if(
                        (classKey & ~SPATIAL_SECTION_KEY_MASK) ==
                        SECTION_AS_CLASS_PARTICLE
                    )
                    {
                        rebuiltParticleTriangleCount +=
                            insertedSection.triangleCount;
                    }
                    else
                    {
                        rebuiltAlphaTriangleCount +=
                            insertedSection.triangleCount;
                    }
                    ++rebuiltSectionCount;
                }
                catch(const SectionMemoryUnavailableError&)
                {
                    destroySectionAS(newSection);
                    g_sectionMemoryOomSkipCount += 1u;
                    g_nonResidentSections.insert(
                        classKey & SPATIAL_SECTION_KEY_MASK
                    );
                    RTLogFlushed(
                        "[SECTION OOM] build skipped (out of device memory), key=" +
                        std::to_string(classKey) +
                        " totalSkips=" +
                        std::to_string(g_sectionMemoryOomSkipCount)
                    );
                    return;
                }
                catch(...)
                {
                    destroySectionAS(newSection);
                    throw;
                }
            };

        if(update.second.opaque.empty() &&
           update.second.ommCutout.empty() &&
           update.second.ommLeaves.empty() &&
           update.second.alpha.empty() &&
           update.second.water.empty() &&
           update.second.entity.empty() &&
           update.second.localPlayer.empty() &&
           update.second.particle.empty() &&
           update.second.hand.empty())
        {
            ++removedSectionCount;
        }

        struct RtGeometryClassPlan
        {
            uint64_t classKey;
            std::span<const Vertex> vertices;
            bool opaqueGeometry;
            const OmmCutoutInput* ommInput;
            std::span<const float> vertexMotion;
            std::span<const SectionVertex> packed;
        };

        constexpr size_t RT_GEOMETRY_CLASS_COUNT = 9u;

        const RtGeometryClassPlan geometryClassPlan[RT_GEOMETRY_CLASS_COUNT] =
        {
            { spatialSectionKey | SECTION_AS_CLASS_OPAQUE,
              update.second.opaque, true, nullptr, {},
              update.second.opaquePacked },
            { spatialSectionKey | SECTION_AS_CLASS_OMM,
              update.second.ommCutout, false,
              update.second.hasOmmInput ? &update.second.ommInput : nullptr,
              {}, update.second.ommCutoutPacked },
            { spatialSectionKey | SECTION_AS_CLASS_OMM_LEAVES,
              update.second.ommLeaves, false,
              update.second.hasOmmLeavesInput ? &update.second.ommLeavesInput : nullptr,
              {}, update.second.ommLeavesPacked },
            { spatialSectionKey | SECTION_AS_CLASS_ALPHA,
              update.second.alpha, false, nullptr, {},
              update.second.alphaPacked },
            { spatialSectionKey | SECTION_AS_CLASS_WATER,
              update.second.water, false, nullptr, {},
              update.second.waterPacked },
            { spatialSectionKey | SECTION_AS_CLASS_ENTITY,
              update.second.entity, false, nullptr,
              update.second.entityMotion, {} },
            { spatialSectionKey | SECTION_AS_CLASS_LOCAL_PLAYER,
              update.second.localPlayer, false, nullptr,
              update.second.localPlayerMotion, {} },
            { spatialSectionKey | SECTION_AS_CLASS_PARTICLE,
              update.second.particle, false, nullptr,
              update.second.particleMotion, {} },
            { spatialSectionKey | SECTION_AS_CLASS_HAND,
              update.second.hand, false, nullptr,
              update.second.handMotion, {} }
        };

        bool sectionWithinOmmRange = true;
        if(ommCamUbo != nullptr)
        {
            float secCx = 0.0f;
            float secCy = 0.0f;
            float secCz = 0.0f;
            vramSectionCenterFromSpatialKey(
                spatialSectionKey,
                secCx,
                secCy,
                secCz
            );
            const float dx = secCx - ommCamUbo->playerX;
            const float dy = secCy - ommCamUbo->playerY;
            const float dz = secCz - ommCamUbo->playerZ;
            sectionWithinOmmRange =
                (dx * dx + dy * dy + dz * dz) <= kOmmMaxDistanceSq;
        }

        for(size_t classIndex = 0u;
            classIndex < RT_GEOMETRY_CLASS_COUNT;
            ++classIndex)
        {
            const RtGeometryClassPlan& plan =
                geometryClassPlan[classIndex];

            if(!forceReset &&
               isDynamicBlasClass(plan.classKey) &&
               activeDirtyDynamicClasses.find(plan.classKey) ==
                   activeDirtyDynamicClasses.end())
            {
                continue;
            }

            const uint64_t planClassBits =
                plan.classKey & ~SPATIAL_SECTION_KEY_MASK;
            const OmmCutoutInput* effectiveOmmInput = plan.ommInput;
            if(effectiveOmmInput != nullptr &&
               (planClassBits == SECTION_AS_CLASS_OMM ||
                planClassBits == SECTION_AS_CLASS_OMM_LEAVES))
            {
                bool isHotChurnSection = false;
                if constexpr (kOmmHotSectionDebounceOpt)
                {
                    auto lastIt = s_ommSectionLastRebuildFrame.find(plan.classKey);
                    if(!forceReset &&
                       lastIt != s_ommSectionLastRebuildFrame.end() &&
                       g_perfL10FrameSerial >= lastIt->second &&
                       (g_perfL10FrameSerial - lastIt->second) <= kOmmHotDebounceWindowFrames)
                    {
                        isHotChurnSection = true;
                    }
                    s_ommSectionLastRebuildFrame[plan.classKey] = g_perfL10FrameSerial;
                }
                const size_t ommBytes = effectiveOmmInput->data.size();
                const bool allowOmm =
                    !isHotChurnSection &&
                    sectionWithinOmmRange &&
                    ommBytes <= kMaxSingleSectionOmmBytes &&
                    ommSectionsCreatedThisFrame < kMaxOmmBuildsPerFrame &&
                    (ommSectionsCreatedThisFrame == 0u ||
                     ommBytesCreatedThisFrame + ommBytes <= kMaxOmmBytesPerFrame) &&
                    (sOmmMsPerFrameCap <= 0.0 ||
                     ommSectionsCreatedThisFrame == 0u ||
                     ommMsThisFrame < sOmmMsPerFrameCap);
                if(allowOmm)
                {
                    ++ommSectionsCreatedThisFrame;
                    ommBytesCreatedThisFrame += ommBytes;
                }
                else
                {
                    effectiveOmmInput = nullptr;
                    ++ommFallbackAnyHitThisFrame;
                }
            }

            const double sectionClassCreateMsBefore =
                g_sectionASCreateMs;

            const double sectionClassRetireMsBefore =
                g_sectionASRetireMs;

            const std::chrono::steady_clock::time_point sectionClassStart =
                std::chrono::steady_clock::now();

            rebuildGeometryClass(
                plan.classKey,
                plan.vertices,
                plan.opaqueGeometry,
                effectiveOmmInput,
                plan.vertexMotion,
                plan.packed
            );

            // 2026-11-12：单段宽打点。此前 buildLoopMs 只有"每 600 帧一条 counters"
            // 的全局累计（峰值 13.4ms 无法归因）。这里用全局计数器差值把一次调用
            // 拆成 createSectionBLAS / retire / 其它（refit 判等 + 三角分类），
            // 只加计时，不改任何逻辑。阈值：ORION_SECTION_SLOW_MS，默认 0.5。
            const double sectionClassMs =
                std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - sectionClassStart
                ).count();

            static const double s_sectionSlowLogMs = []
            {
                const char* raw = std::getenv("ORION_SECTION_SLOW_MS");

                if(raw == nullptr || raw[0] == '\0')
                {
                    return 0.5;
                }

                const double parsed = std::atof(raw);

                return parsed <= 0.0 ? 0.5 : parsed;
            }();

            bldClassSumMs += sectionClassMs;
            ++bldClassCalls;
            // g_sectionBuildOmmMs 是「最后一次 createSectionBLAS」的值，非 OMM
            // 段会读到陈旧值 ⇒ 只累加本段确实走 OMM 创建的那次。
            if(effectiveOmmInput != nullptr)
            {
                ommMsThisFrame += g_sectionBuildOmmMs;
            }

            if(sectionClassMs >= s_sectionSlowLogMs)
            {
                const double sectionClassCreateMs =
                    g_sectionASCreateMs - sectionClassCreateMsBefore;

                const double sectionClassRetireMs =
                    g_sectionASRetireMs - sectionClassRetireMsBefore;

                (CPUPERF_QUIET_HOT_LOGS ? RTLog : RTLogFlushed)(
                    "[RT SECTION SLOW] frame=" +
                    std::to_string(g_perfL10FrameSerial) +
                    " key=" + std::to_string(plan.classKey) +
                    " verts=" + std::to_string(plan.vertices.size()) +
                    " totalMs=" + std::to_string(sectionClassMs) +
                    " createMs=" + std::to_string(sectionClassCreateMs) +
                    " retireMs=" + std::to_string(sectionClassRetireMs) +
                    " opaque=" + std::string(plan.opaqueGeometry ? "1" : "0") +
                    " prepMs=" + std::to_string(g_sectionBuildPrepMs) +
                    " ommMs=" + std::to_string(g_sectionBuildOmmMs) +
                    " bufMs=" + std::to_string(g_sectionBuildBufMs) +
                    " vkBufMs=" + std::to_string(g_sectionBuildVkBufMs) +
                    " reqMs=" + std::to_string(g_sectionBuildReqMs) +
                    " sizesMs=" + std::to_string(g_sectionBuildSizesMs) +
                    " memMs=" + std::to_string(g_sectionBuildMemMs) +
                    " asMs=" + std::to_string(g_sectionBuildAsMs) +
                    " addrMs=" + std::to_string(g_sectionBuildAddrMs) +
                    " otherMs=" + std::to_string(
                        sectionClassMs -
                        sectionClassCreateMs -
                        sectionClassRetireMs)
                );
            }
        }
    }

    perfL10AfterBuildLoop =
        std::chrono::steady_clock::now();

    // 2026-11-12：bld 归因。total 里 class 之和之外的部分就是 update 循环骨架
    // （arena 代际校验、g_sectionBLAS 查找、pendingUploads 扩容、requeue 等）。
    {
        const double bldTotalMs =
            std::chrono::duration<double, std::milli>(
                perfL10AfterBuildLoop - perfL10BuildLoopStart
            ).count();

        if(ommFallbackAnyHitThisFrame > 0u &&
           (g_perfL10FrameSerial % 60u) == 0u)
        {
            (CPUPERF_QUIET_HOT_LOGS ? RTLog : RTLogFlushed)(
                "[RT OMM GATE] frame=" +
                std::to_string(g_perfL10FrameSerial) +
                " fallbackAnyHit=" + std::to_string(ommFallbackAnyHitThisFrame) +
                " created=" + std::to_string(ommSectionsCreatedThisFrame) +
                " ommKB=" + std::to_string(ommBytesCreatedThisFrame / 1024u) +
                " ommMsThisFrame=" + std::to_string(ommMsThisFrame) +
                " capMs=" + std::to_string(sOmmMsPerFrameCap)
            );
        }

        if(bldTotalMs >= 5.0)
        {
            (CPUPERF_QUIET_HOT_LOGS ? RTLog : RTLogFlushed)(
                "[RT BLD BREAKDOWN] frame=" +
                std::to_string(g_perfL10FrameSerial) +
                " totalMs=" + std::to_string(bldTotalMs) +
                " classSumMs=" + std::to_string(bldClassSumMs) +
                " skelMs=" + std::to_string(bldTotalMs - bldClassSumMs) +
                " updateN=" + std::to_string(bldUpdateCount) +
                " classCalls=" + std::to_string(bldClassCalls)
            );
        }
    }

    std::chrono::steady_clock::time_point rtxTailAfterStaging =
        perfL10AfterBuildLoop;
    std::chrono::steady_clock::time_point rtxPreCmdAfterOrdered =
        perfL10AfterBuildLoop;
    std::chrono::steady_clock::time_point rtxPreCmdAfterEvict =
        perfL10AfterBuildLoop;
    std::chrono::steady_clock::time_point rtxPreCmdAfterInstances =
        perfL10AfterBuildLoop;
    std::chrono::steady_clock::time_point rtxPreCmdAfterTlas =
        perfL10AfterBuildLoop;
    std::chrono::steady_clock::time_point rtxTailBeforeCommandRecord =
        perfL10AfterBuildLoop;
    std::chrono::steady_clock::time_point rtxTailAfterCommandRecord =
        perfL10AfterBuildLoop;
    std::chrono::steady_clock::time_point rtxTailAfterFenceWait =
        perfL10AfterBuildLoop;
    std::chrono::steady_clock::time_point rtxTailAfterSubmit =
        perfL10AfterBuildLoop;

    {
        const double buildLoopMs =
            std::chrono::duration<double, std::milli>(
                perfL10AfterBuildLoop - perfL10BuildLoopStart
            ).count();

        if(buildLoopMs > g_geometryMaxBuildLoopMs)
        {
            g_geometryMaxBuildLoopMs = buildLoopMs;
        }
    }

    if(!sectionUpdates.empty())
    {
        g_sectionRebuildBatchCap = std::min<size_t>(
            SECTION_REBUILD_MAX_SECTIONS_PER_BATCH,
            g_sectionRebuildBatchCap + 2u
        );
    }
    g_sectionRebuildInterrupted = false;
    g_sectionRebuildContinueFrame = 0u;


    VkBuffer vertexStagingBuffer =
        VK_NULL_HANDLE;

    VkDeviceMemory vertexStagingMemory =
        VK_NULL_HANDLE;


    if(!pendingUploads.empty())
    {
        RtxSectionBuildBufferSlot vertexStagingSlot;
        void* mappedStaging = nullptr;
        bool tempMappedStaging = false;

        if(g_vertexStagingPool.tryAcquire(totalStagingBytes, vertexStagingSlot))
        {
            vertexStagingBuffer = vertexStagingSlot.buffer;
            vertexStagingMemory = vertexStagingSlot.memory;
            mappedStaging = vertexStagingSlot.mapped;

            g_sectionBuildPoolReuseCount += 1u;
        }
        else
        {

            const VkDeviceSize vertexStagingSlotBytes =
                sectionBuildPoolSlotBytes(totalStagingBytes);

            createBuffer(
                g_device,
                g_physicalDevice,
                vertexStagingSlotBytes,
                VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                vertexStagingBuffer,
                vertexStagingMemory,
                true
            );

            if(vkMapMemory(
                   g_device,
                   vertexStagingMemory,
                   0,
                   VK_WHOLE_SIZE,
                   0,
                   &mappedStaging) != VK_SUCCESS)
            {
                mappedStaging = nullptr;
            }

            g_vertexStagingPool.adopt(
                vertexStagingBuffer,
                vertexStagingMemory,
                vertexStagingSlotBytes,
                mappedStaging
            );

            g_sectionBuildPoolAllocCount += 1u;
        }

        if(mappedStaging == nullptr)
        {
            check(
                vkMapMemory(
                    g_device,
                    vertexStagingMemory,
                    0,
                    totalStagingBytes,
                    0,
                    &mappedStaging
                ),
                "map batched Section staging buffer failed"
            );
            tempMappedStaging = true;
        }


        uint8_t* stagingBytes =
            static_cast<uint8_t*>(
                mappedStaging
            );


        for(const PendingSectionUpload& upload : pendingUploads)
        {
            if(upload.activeTrimUpload)
            {
                if(upload.stagingVertexBytes > 0u && !upload.vertices.empty())
                {
                    std::memcpy(
                        stagingBytes + static_cast<size_t>(upload.stagingOffset),
                        upload.vertices.data(),
                        static_cast<size_t>(upload.stagingVertexBytes)
                    );
                }

                if(upload.stagingMotionBytes > 0u)
                {
                    uint8_t* const motDst =
                        stagingBytes + static_cast<size_t>(upload.stagingMotionOffset);
                    const size_t copyBytes = upload.motion.empty()
                        ? 0u
                        : std::min(
                              static_cast<size_t>(upload.stagingMotionBytes),
                              upload.motion.size() * sizeof(float)
                          );
                    if(copyBytes > 0u)
                    {
                        std::memcpy(motDst, upload.motion.data(), copyBytes);
                    }
                    if(static_cast<size_t>(upload.stagingMotionBytes) > copyBytes)
                    {
                        std::memset(
                            motDst + copyBytes,
                            0,
                            static_cast<size_t>(upload.stagingMotionBytes) - copyBytes
                        );
                    }
                }
                continue;
            }

            const VkDeviceSize vertexOnlyBytes =
                static_cast<VkDeviceSize>(
                    upload.vertices.size()
                ) *
                static_cast<VkDeviceSize>(
                    upload.section->vertexStride);

            if(upload.section->packedSectionVertices &&
               upload.packed.size() == upload.vertices.size())
            {
                std::memcpy(
                    stagingBytes +
                        static_cast<size_t>(upload.stagingOffset),
                    upload.packed.data(),
                    static_cast<size_t>(upload.vertices.size()) *
                        sizeof(SectionVertex)
                );
            }
            else if(upload.section->packedSectionVertices)
            {
                SectionVertex* const packed =
                    reinterpret_cast<SectionVertex*>(
                        stagingBytes +
                        static_cast<size_t>(upload.stagingOffset));

                const std::span<const Vertex> source = upload.vertices;

                for(size_t vertexIndex = 0u;
                    vertexIndex < source.size();
                    ++vertexIndex)
                {
                    packed[vertexIndex] = makeSectionVertex(source[vertexIndex]);
                }
            }
            else
            {
                std::memcpy(
                    stagingBytes +
                        static_cast<size_t>(
                            upload.stagingOffset
                        ),
                    upload.vertices.data(),
                    static_cast<size_t>(
                        vertexOnlyBytes
                    )
                );
            }

            const VkDeviceSize allocatedVertexRegionBytes =
                (upload.section->vertexMotionFloats != 0u)
                    ? upload.section->vertexMotionOffset
                    : upload.section->vertexBytes;

            if(!upload.section->packedSectionVertices &&
               allocatedVertexRegionBytes > vertexOnlyBytes &&
               !upload.vertices.empty())
            {
                // Pad trailing bucketed dynamic slots with finite zero-area
                // collapsed triangles so MODE_UPDATE never sees active<->NaN transitions.
                Vertex deg{};
                deg.x = upload.vertices[0].x;
                deg.y = upload.vertices[0].y;
                deg.z = upload.vertices[0].z;
                Vertex* const padDst =
                    reinterpret_cast<Vertex*>(
                        stagingBytes +
                        static_cast<size_t>(upload.stagingOffset) +
                        static_cast<size_t>(vertexOnlyBytes));
                const size_t padCount =
                    static_cast<size_t>(allocatedVertexRegionBytes - vertexOnlyBytes) /
                    sizeof(Vertex);
                for(size_t padIdx = 0u; padIdx < padCount; ++padIdx)
                {
                    padDst[padIdx] = deg;
                }
            }

            const VkDeviceSize motionTailBytes =
                upload.section->vertexBytes -
                allocatedVertexRegionBytes;

            if(motionTailBytes > 0u)
            {
                uint8_t* const tail =
                    stagingBytes +
                    static_cast<size_t>(upload.stagingOffset) +
                    static_cast<size_t>(allocatedVertexRegionBytes);

                const size_t copyBytes = upload.motion.empty()
                    ? 0u
                    : std::min(
                          static_cast<size_t>(motionTailBytes),
                          upload.motion.size() * sizeof(float)
                      );

                if(copyBytes > 0u)
                {
                    std::memcpy(
                        tail,
                        upload.motion.data(),
                        copyBytes
                    );
                }

                if(static_cast<size_t>(motionTailBytes) > copyBytes)
                {
                    std::memset(
                        tail + copyBytes,
                        0,
                        static_cast<size_t>(motionTailBytes) - copyBytes
                    );
                }
            }
        }


        if(tempMappedStaging)
        {
            vkUnmapMemory(
                g_device,
                vertexStagingMemory
            );
        }
    }


    rtxTailAfterStaging = std::chrono::steady_clock::now();

    // 2026-11-07i：本帧的段全部消费完（staging 已把顶点拷走），队列为空时
    // 复位 capture arena。还有在途段（捕获线程已 commit 但渲染线程没取）时
    // 跳过，留到下一帧 —— 否则会把它们的数据覆盖掉。
    {
        size_t queuedSegments = 0u;

        {
            std::lock_guard<std::mutex> capturedLock(g_capturedSectionsMutex);
            queuedSegments = g_capturedSections.size() - g_capturedSectionsHead;
        }

        captureArenaTryReset(queuedSegments);
    }

    // 2026-11-07k：跨帧复用（见 pendingUploads 的说明）。
    static std::vector<RTSectionAS*> orderedSections;

    // 2026-11-10：截面集合缓存。
    //
    // 触发 rebuild 的源有两类：世界/区块几何变化（markWorldGeometryDirty(true)，
    // 会 bump terrain revision）与实体/粒子变化（markWorldGeometryDirty(false)，
    // 只 bump world revision）。后者**完全不改变 section 集合**，却会重跑下面
    // 三步：重建+排序 orderedSections、逐 section 写地址槽与角色表、
    // rebuildLodCoverage 整表重建。这三步只依赖集合本身 ⇒ 用 terrain revision
    // 做缓存键。实测 rebuild 占 geometry 段 100%（other≈0.01ms），
    // 中位 2.83ms / p90 12.8ms，其中排序与整表重建是大头。
    //
    // 回退：ORION_SECTION_ROLE_CACHE=0（每次都重建，逐位回到改动前）。
    // 2026-11-10 事故后改为**默认关闭**：
    // 09:02 一局在进世界约 1 分钟后崩溃（VK semaphore 5s 超时 ⇒ GPU 挂死）。
    // 最可能的原因是缓存里的 RTSectionAS* 变成了悬垂指针 —— 某个 section 被销毁
    // 但没 bump terrain revision 时，复用旧列表会拿已释放的 blasAddress 去建
    // TLAS。缓存本身没有代际校验，无法区分"同一指针换了内容"。
    // 现在只在该 env 显式置 1 时启用，用于单独复现/验证。
    static const bool s_sectionRoleCacheEnabled = []()
    {
        const char* raw = std::getenv("ORION_SECTION_ROLE_CACHE");
        // 2026-11-12：默认开启。判等已补上"集合内容指纹 + slot 剔除保护"（见下方
        // sectionSetFingerprintNow），能区分"同一 revision 但段被原地替换/指针复用"，
        // 这是 2026-11-10 悬垂指针事故的关键缺口。回退：ORION_SECTION_ROLE_CACHE=0。
        return raw == nullptr || raw[0] != '0';
    }();
    static uint64_t s_orderedSectionsRevision = ~0ull;
    static size_t s_orderedSectionsCount = 0u;
    static uint64_t s_orderedSectionsFingerprint = 0xcbf29ce484222325ull;
    static size_t s_orderedTerrainCount = 0u;
    static uint64_t s_orderedTerrainFingerprint = 0xcbf29ce484222325ull;
    static size_t s_orderedDynamicCount = 0u;
    static uint64_t s_orderedDynamicFingerprint = 0xcbf29ce484222325ull;
    static std::vector<RTSectionAS*> s_dynamicSectionsScratch;
    static std::vector<std::pair<uint64_t, RTSectionAS*>> s_orderedKeyPtrScratch;

    const uint64_t sectionRevisionNow =
        g_terrainGeometryRevision.load(std::memory_order_acquire);

    uint64_t terrainFingerprintNow = 0xcbf29ce484222325ull;
    size_t terrainCountNow = 0u;
    uint64_t dynamicFingerprintNow = 0xcbf29ce484222325ull;
    size_t dynamicCountNow = 0u;
    bool hasAnyLodInBlas = false;
    s_dynamicSectionsScratch.clear();

    const bool cachedSectionListTruncated =
        orderedSections.size() != s_orderedSectionsCount;

    const size_t pendingTerrainDeltaCount =
        s_pendingOrderedErasedTerrainKeys.size() +
        s_pendingOrderedUpsertedTerrainKeys.size();

    bool usedIncrementalOrd = false;
    if(kWorldGeomOrdAndCapR9Opt &&
       s_sectionRoleCacheEnabled &&
       s_trackedDynamicBlasValid &&
       s_cachedOrderedTerrainValid &&
       !cachedSectionListTruncated &&
       !s_orderedHadSlotFailure &&
       !s_pendingOrderedNeedsLodRescan &&
       !s_cachedHasAnyLodInBlas &&
       orderedSections.size() == s_orderedSectionKeys.size() &&
       g_terrainBlasMutationSerial == s_trackedOrderedBlasSerial &&
       pendingTerrainDeltaCount <= 64u)
    {
        for(const uint64_t erasedKey : s_pendingOrderedErasedTerrainKeys)
        {
            auto keyIt = std::lower_bound(
                s_orderedSectionKeys.begin(),
                s_orderedSectionKeys.end(),
                erasedKey
            );
            if(keyIt != s_orderedSectionKeys.end() && *keyIt == erasedKey)
            {
                const size_t idx =
                    static_cast<size_t>(keyIt - s_orderedSectionKeys.begin());
                s_orderedSectionKeys.erase(keyIt);
                orderedSections.erase(
                    orderedSections.begin() + static_cast<std::ptrdiff_t>(idx)
                );
            }
        }
        s_pendingOrderedErasedTerrainKeys.clear();

        for(const uint64_t upsertKey : s_pendingOrderedUpsertedTerrainKeys)
        {
            auto blasIt = g_sectionBLAS.find(upsertKey);
            if(blasIt == g_sectionBLAS.end())
            {
                auto keyIt = std::lower_bound(
                    s_orderedSectionKeys.begin(),
                    s_orderedSectionKeys.end(),
                    upsertKey
                );
                if(keyIt != s_orderedSectionKeys.end() && *keyIt == upsertKey)
                {
                    const size_t idx =
                        static_cast<size_t>(keyIt - s_orderedSectionKeys.begin());
                    s_orderedSectionKeys.erase(keyIt);
                    orderedSections.erase(
                        orderedSections.begin() + static_cast<std::ptrdiff_t>(idx)
                    );
                }
                continue;
            }
            RTSectionAS* section = &blasIt->second;
            if(section->blas == VK_NULL_HANDLE ||
               section->blasAddress == 0 ||
               section->vertexAddress == 0)
            {
                throw std::runtime_error(
                    "Section AS map contains an incomplete entry"
                );
            }
            if(!ensureSectionVertexAddressSlot(*section))
            {
                s_orderedHadSlotFailure = true;
                auto keyIt = std::lower_bound(
                    s_orderedSectionKeys.begin(),
                    s_orderedSectionKeys.end(),
                    upsertKey
                );
                if(keyIt != s_orderedSectionKeys.end() && *keyIt == upsertKey)
                {
                    const size_t idx =
                        static_cast<size_t>(keyIt - s_orderedSectionKeys.begin());
                    s_orderedSectionKeys.erase(keyIt);
                    orderedSections.erase(
                        orderedSections.begin() + static_cast<std::ptrdiff_t>(idx)
                    );
                }
                continue;
            }
            writeSectionRoleSlot(*section);
            auto keyIt = std::lower_bound(
                s_orderedSectionKeys.begin(),
                s_orderedSectionKeys.end(),
                upsertKey
            );
            const size_t idx =
                static_cast<size_t>(keyIt - s_orderedSectionKeys.begin());
            if(keyIt != s_orderedSectionKeys.end() && *keyIt == upsertKey)
            {
                orderedSections[idx] = section;
            }
            else
            {
                s_orderedSectionKeys.insert(keyIt, upsertKey);
                orderedSections.insert(
                    orderedSections.begin() + static_cast<std::ptrdiff_t>(idx),
                    section
                );
            }
        }
        s_pendingOrderedUpsertedTerrainKeys.clear();

        for(const uint64_t dynKey : s_trackedDynamicBlasKeys)
        {
            const auto dynIt = g_sectionBLAS.find(dynKey);
            if(dynIt == g_sectionBLAS.end())
            {
                continue;
            }
            uint64_t entryHash = 0xcbf29ce484222325ull;
            entryHash = (entryHash ^ dynIt->first) * 0x100000001b3ull;
            entryHash =
                (entryHash ^
                 static_cast<uint64_t>(
                     reinterpret_cast<uintptr_t>(&dynIt->second))) *
                0x100000001b3ull;
            entryHash =
                (entryHash ^
                 static_cast<uint64_t>(dynIt->second.blasAddress)) *
                0x100000001b3ull;
            entryHash =
                (entryHash ^
                 static_cast<uint64_t>(dynIt->second.vertexAddress)) *
                0x100000001b3ull;
            entryHash =
                (entryHash ^
                 static_cast<uint64_t>(dynIt->second.triangleCount)) *
                0x100000001b3ull;

            dynamicFingerprintNow += entryHash;
            ++dynamicCountNow;
            s_dynamicSectionsScratch.push_back(&dynIt->second);
        }
        std::sort(
            s_dynamicSectionsScratch.begin(),
            s_dynamicSectionsScratch.end(),
            [](const RTSectionAS* a, const RTSectionAS* b)
            {
                return a->sectionKey < b->sectionKey;
            }
        );

        const bool incDynamicUnchanged =
            dynamicCountNow == s_orderedDynamicCount &&
            dynamicFingerprintNow == s_orderedDynamicFingerprint;
        if(!incDynamicUnchanged)
        {
            size_t writeIdx = 0u;
            for(size_t readIdx = 0u; readIdx < s_orderedSectionKeys.size(); ++readIdx)
            {
                if(!isDynamicSpatialKey(s_orderedSectionKeys[readIdx]))
                {
                    if(writeIdx != readIdx)
                    {
                        s_orderedSectionKeys[writeIdx] = s_orderedSectionKeys[readIdx];
                        orderedSections[writeIdx] = orderedSections[readIdx];
                    }
                    ++writeIdx;
                }
            }
            s_orderedSectionKeys.resize(writeIdx);
            orderedSections.resize(writeIdx);

            // 2026-12-25 (§146A): Linear O(N) backward in-place merge of sorted terrain keys and
            // sorted s_dynamicSectionsScratch (replaces ~80x O(N) vector::insert mid-array shifts).
            // Rollback: set kORD_LINEAR_MERGE_OPT = false.
            static constexpr bool kORD_LINEAR_MERGE_OPT = true;
            if constexpr (kORD_LINEAR_MERGE_OPT)
            {
                size_t validDynCount = 0u;
                for(size_t di = 0u; di < s_dynamicSectionsScratch.size(); ++di)
                {
                    RTSectionAS* section = s_dynamicSectionsScratch[di];
                    if(section->blas == VK_NULL_HANDLE ||
                       section->blasAddress == 0 ||
                       section->vertexAddress == 0)
                    {
                        throw std::runtime_error(
                            "Section AS map contains an incomplete entry"
                        );
                    }
                    if(!ensureSectionVertexAddressSlot(*section))
                    {
                        s_orderedHadSlotFailure = true;
                        continue;
                    }
                    writeSectionRoleSlot(*section);
                    s_dynamicSectionsScratch[validDynCount++] = section;
                }

                const size_t terrainN = s_orderedSectionKeys.size();
                if(validDynCount > 0u)
                {
                    s_orderedSectionKeys.resize(terrainN + validDynCount);
                    orderedSections.resize(terrainN + validDynCount);
                    size_t ti = terrainN;
                    size_t di = validDynCount;
                    size_t wi = terrainN + validDynCount;
                    while(di > 0u)
                    {
                        RTSectionAS* dynSec = s_dynamicSectionsScratch[di - 1u];
                        if(ti > 0u && s_orderedSectionKeys[ti - 1u] > dynSec->sectionKey)
                        {
                            s_orderedSectionKeys[wi - 1u] = s_orderedSectionKeys[ti - 1u];
                            orderedSections[wi - 1u] = orderedSections[ti - 1u];
                            --ti;
                        }
                        else
                        {
                            s_orderedSectionKeys[wi - 1u] = dynSec->sectionKey;
                            orderedSections[wi - 1u] = dynSec;
                            --di;
                        }
                        --wi;
                    }
                }
            }
            else
            {
                for(RTSectionAS* section : s_dynamicSectionsScratch)
                {
                    if(section->blas == VK_NULL_HANDLE ||
                       section->blasAddress == 0 ||
                       section->vertexAddress == 0)
                    {
                        throw std::runtime_error(
                            "Section AS map contains an incomplete entry"
                        );
                    }
                    if(!ensureSectionVertexAddressSlot(*section))
                    {
                        s_orderedHadSlotFailure = true;
                        continue;
                    }
                    writeSectionRoleSlot(*section);
                    auto keyIt = std::lower_bound(
                        s_orderedSectionKeys.begin(),
                        s_orderedSectionKeys.end(),
                        section->sectionKey
                    );
                    const size_t idx =
                        static_cast<size_t>(keyIt - s_orderedSectionKeys.begin());
                    s_orderedSectionKeys.insert(keyIt, section->sectionKey);
                    orderedSections.insert(
                        orderedSections.begin() + static_cast<std::ptrdiff_t>(idx),
                        section
                    );
                }
            }
        }

        if(s_orderedHadSlotFailure || orderedSections.size() == g_sectionBLAS.size())
        {
            hasAnyLodInBlas = s_cachedHasAnyLodInBlas;
            s_orderedSectionsRevision = sectionRevisionNow;
            s_cachedTerrainBlasSerial = g_terrainBlasMutationSerial;
            s_orderedDynamicCount = dynamicCountNow;
            s_orderedDynamicFingerprint = dynamicFingerprintNow;
            s_orderedSectionsCount = orderedSections.size();
            s_orderedTerrainCount =
                (orderedSections.size() >= dynamicCountNow)
                    ? (orderedSections.size() - dynamicCountNow)
                    : 0u;
            ++s_ordIncrementalHits;
            ++s_dynFastPathHits;
            usedIncrementalOrd = true;
        }
        else
        {
            // Size mismatch safety net: fall through to full resync.
            s_dynamicSectionsScratch.clear();
            dynamicCountNow = 0u;
            dynamicFingerprintNow = 0xcbf29ce484222325ull;
        }
    }

    if(!usedIncrementalOrd)
    {
    const bool canUseDynamicOnlyRoleScan =
        s_sectionRoleCacheEnabled &&
        s_trackedDynamicBlasValid &&
        s_cachedOrderedTerrainValid &&
        !cachedSectionListTruncated &&
        !s_orderedHadSlotFailure &&
        sectionRevisionNow == s_orderedSectionsRevision &&
        g_terrainBlasMutationSerial == s_cachedTerrainBlasSerial;

    if(canUseDynamicOnlyRoleScan)
    {
        ++s_dynFastPathHits;
        hasAnyLodInBlas = s_cachedHasAnyLodInBlas;
        terrainCountNow = s_orderedTerrainCount;
        terrainFingerprintNow = s_orderedTerrainFingerprint;

        for(const uint64_t dynKey : s_trackedDynamicBlasKeys)
        {
            const auto dynIt = g_sectionBLAS.find(dynKey);
            if(dynIt == g_sectionBLAS.end())
            {
                continue;
            }
            uint64_t entryHash = 0xcbf29ce484222325ull;
            entryHash = (entryHash ^ dynIt->first) * 0x100000001b3ull;
            entryHash =
                (entryHash ^
                 static_cast<uint64_t>(
                     reinterpret_cast<uintptr_t>(&dynIt->second))) *
                0x100000001b3ull;
            entryHash =
                (entryHash ^
                 static_cast<uint64_t>(dynIt->second.blasAddress)) *
                0x100000001b3ull;
            entryHash =
                (entryHash ^
                 static_cast<uint64_t>(dynIt->second.vertexAddress)) *
                0x100000001b3ull;
            entryHash =
                (entryHash ^
                 static_cast<uint64_t>(dynIt->second.triangleCount)) *
                0x100000001b3ull;

            dynamicFingerprintNow += entryHash;
            ++dynamicCountNow;
            s_dynamicSectionsScratch.push_back(&dynIt->second);
        }
        std::sort(
            s_dynamicSectionsScratch.begin(),
            s_dynamicSectionsScratch.end(),
            [](const RTSectionAS* a, const RTSectionAS* b)
            {
                return a->sectionKey < b->sectionKey;
            });
    }
    else
    {
        ++s_dynFastPathMisses;
        s_trackedDynamicBlasKeys.clear();
        s_orderedKeyPtrScratch.clear();
        s_orderedKeyPtrScratch.reserve(g_sectionBLAS.size());
        for(auto& fingerprintEntry : g_sectionBLAS)
        {
            s_orderedKeyPtrScratch.emplace_back(
                fingerprintEntry.first,
                &fingerprintEntry.second);
            const uint64_t entrySpatialKey =
                fingerprintEntry.first & SPATIAL_SECTION_KEY_MASK;
            if(!hasAnyLodInBlas &&
               (((fingerprintEntry.first & VOXY_LOD_RESERVED_Y) == VOXY_LOD_RESERVED_Y) ||
                isDhLodSpatialKey(entrySpatialKey)))
            {
                hasAnyLodInBlas = true;
            }
            uint64_t entryHash = 0xcbf29ce484222325ull;
            entryHash = (entryHash ^ fingerprintEntry.first) * 0x100000001b3ull;
            entryHash =
                (entryHash ^
                 static_cast<uint64_t>(
                     reinterpret_cast<uintptr_t>(&fingerprintEntry.second))) *
                0x100000001b3ull;
            entryHash =
                (entryHash ^
                 static_cast<uint64_t>(fingerprintEntry.second.blasAddress)) *
                0x100000001b3ull;
            entryHash =
                (entryHash ^
                 static_cast<uint64_t>(fingerprintEntry.second.vertexAddress)) *
                0x100000001b3ull;
            entryHash =
                (entryHash ^
                 static_cast<uint64_t>(fingerprintEntry.second.triangleCount)) *
                0x100000001b3ull;

            const bool isDynamicEntry =
                isDynamicSpatialKey(fingerprintEntry.first);
            if(isDynamicEntry)
            {
                dynamicFingerprintNow += entryHash;
                ++dynamicCountNow;
                s_dynamicSectionsScratch.push_back(&fingerprintEntry.second);
                s_trackedDynamicBlasKeys.insert(fingerprintEntry.first);
            }
            else
            {
                terrainFingerprintNow =
                    (terrainFingerprintNow ^ entryHash) * 0x100000001b3ull;
                ++terrainCountNow;
            }
        }
        s_trackedDynamicBlasValid = true;
        s_cachedHasAnyLodInBlas = hasAnyLodInBlas;
    }

    const uint64_t sectionSetFingerprintNow =
        (terrainFingerprintNow ^ dynamicFingerprintNow) * 0x100000001b3ull;

    const bool terrainUnchanged =
        s_sectionRoleCacheEnabled &&
        !cachedSectionListTruncated &&
        !s_orderedHadSlotFailure &&
        sectionRevisionNow == s_orderedSectionsRevision &&
        terrainCountNow == s_orderedTerrainCount &&
        terrainFingerprintNow == s_orderedTerrainFingerprint;

    const bool dynamicUnchanged =
        dynamicCountNow == s_orderedDynamicCount &&
        dynamicFingerprintNow == s_orderedDynamicFingerprint;

    if(terrainUnchanged && dynamicUnchanged)
    {
        // Everything unchanged: reuse orderedSections, role slots, and LOD coverage.
    }
    else if(terrainUnchanged && !dynamicUnchanged)
    {
        // Batch X (P1): Only dynamic sections (hand/entity/localPlayer/particle) changed.
        // Splice out old ENTITY_RT_SPATIAL_KEY pointers, update slots for dynamic entries
        // only, and insert in sorted sectionKey order without re-sorting terrain or calling
        // rebuildLodCoverage(orderedSections).
        if(s_orderedSectionKeys.size() == orderedSections.size())
        {
            size_t writeIdx = 0u;
            for(size_t readIdx = 0u; readIdx < s_orderedSectionKeys.size(); ++readIdx)
            {
                if(!isDynamicSpatialKey(s_orderedSectionKeys[readIdx]))
                {
                    if(writeIdx != readIdx)
                    {
                        s_orderedSectionKeys[writeIdx] = s_orderedSectionKeys[readIdx];
                        orderedSections[writeIdx] = orderedSections[readIdx];
                    }
                    ++writeIdx;
                }
            }
            s_orderedSectionKeys.resize(writeIdx);
            orderedSections.resize(writeIdx);
        }
        else
        {
            orderedSections.erase(
                std::remove_if(
                    orderedSections.begin(),
                    orderedSections.end(),
                    [](const RTSectionAS* section)
                    {
                        return isDynamicSpatialKey(section->sectionKey);
                    }
                ),
                orderedSections.end()
            );
            s_orderedSectionKeys.clear();
            s_orderedSectionKeys.reserve(orderedSections.size());
            for(const RTSectionAS* sec : orderedSections)
            {
                s_orderedSectionKeys.push_back(sec->sectionKey);
            }
        }

        for(const RTSectionAS* dyn : s_dynamicSectionsScratch)
        {
            if(dyn->blas == VK_NULL_HANDLE ||
               dyn->blasAddress == 0 ||
               dyn->vertexAddress == 0)
            {
                throw std::runtime_error(
                    "Section AS map contains an incomplete entry"
                );
            }
        }

        std::sort(
            s_dynamicSectionsScratch.begin(),
            s_dynamicSectionsScratch.end(),
            [](const RTSectionAS* a, const RTSectionAS* b)
            {
                return a->sectionKey < b->sectionKey;
            }
        );

        size_t activeDynamicCount = 0u;
        // 2026-12-25 (§148): Apply O(N) backward in-place merge to the fallback dynamic-only
        // branch too (was still O(N*M) mid-vector insert). Rollback: set false.
        static constexpr bool kORD_FALLBACK_LINEAR_MERGE_OPT = true;
        if constexpr (kORD_FALLBACK_LINEAR_MERGE_OPT)
        {
            for(size_t di = 0u; di < s_dynamicSectionsScratch.size(); ++di)
            {
                RTSectionAS* section = s_dynamicSectionsScratch[di];
                if(!ensureSectionVertexAddressSlot(*section))
                {
                    s_orderedHadSlotFailure = true;
                    continue;
                }
                writeSectionRoleSlot(*section);
                s_dynamicSectionsScratch[activeDynamicCount++] = section;
            }
            const size_t terrainN = s_orderedSectionKeys.size();
            if(activeDynamicCount > 0u)
            {
                s_orderedSectionKeys.resize(terrainN + activeDynamicCount);
                orderedSections.resize(terrainN + activeDynamicCount);
                size_t ti = terrainN;
                size_t di = activeDynamicCount;
                size_t wi = terrainN + activeDynamicCount;
                while(di > 0u)
                {
                    RTSectionAS* dynSec = s_dynamicSectionsScratch[di - 1u];
                    if(ti > 0u && s_orderedSectionKeys[ti - 1u] > dynSec->sectionKey)
                    {
                        s_orderedSectionKeys[wi - 1u] = s_orderedSectionKeys[ti - 1u];
                        orderedSections[wi - 1u] = orderedSections[ti - 1u];
                        --ti;
                    }
                    else
                    {
                        s_orderedSectionKeys[wi - 1u] = dynSec->sectionKey;
                        orderedSections[wi - 1u] = dynSec;
                        --di;
                    }
                    --wi;
                }
            }
        }
        else
        {
            for(RTSectionAS* section : s_dynamicSectionsScratch)
            {
                if(!ensureSectionVertexAddressSlot(*section))
                {
                    s_orderedHadSlotFailure = true;
                    continue;
                }

                writeSectionRoleSlot(*section);

                auto keyIt = std::lower_bound(
                    s_orderedSectionKeys.begin(),
                    s_orderedSectionKeys.end(),
                    section->sectionKey
                );
                const size_t idx =
                    static_cast<size_t>(keyIt - s_orderedSectionKeys.begin());
                s_orderedSectionKeys.insert(keyIt, section->sectionKey);
                orderedSections.insert(
                    orderedSections.begin() + static_cast<std::ptrdiff_t>(idx),
                    section
                );
                ++activeDynamicCount;
            }
        }

        s_orderedDynamicCount = dynamicCountNow;
        s_orderedDynamicFingerprint = dynamicFingerprintNow;
        s_orderedSectionsCount =
            (activeDynamicCount == dynamicCountNow)
                ? g_sectionBLAS.size()
                : (g_sectionBLAS.size() - (dynamicCountNow - activeDynamicCount));
        s_orderedSectionsFingerprint = sectionSetFingerprintNow;
    }
    else
    {
    s_orderedHadSlotFailure = false;
    s_orderedSectionsRevision = sectionRevisionNow;
    s_cachedTerrainBlasSerial = g_terrainBlasMutationSerial;
    s_cachedOrderedTerrainValid = true;
    s_orderedSectionsFingerprint = sectionSetFingerprintNow;
    s_orderedTerrainCount = terrainCountNow;
    s_orderedTerrainFingerprint = terrainFingerprintNow;
    s_orderedDynamicCount = dynamicCountNow;
    s_orderedDynamicFingerprint = dynamicFingerprintNow;

    if(s_orderedKeyPtrScratch.size() != g_sectionBLAS.size())
    {
        s_orderedKeyPtrScratch.clear();
        s_orderedKeyPtrScratch.reserve(g_sectionBLAS.size());
        for(auto& entry : g_sectionBLAS)
        {
            s_orderedKeyPtrScratch.emplace_back(entry.first, &entry.second);
        }
    }

    std::sort(
        s_orderedKeyPtrScratch.begin(),
        s_orderedKeyPtrScratch.end(),
        [](const std::pair<uint64_t, RTSectionAS*>& a,
           const std::pair<uint64_t, RTSectionAS*>& b)
        {
            return a.first < b.first;
        }
    );

    orderedSections.clear();
    orderedSections.reserve(s_orderedKeyPtrScratch.size());
    s_orderedSectionKeys.clear();
    s_orderedSectionKeys.reserve(s_orderedKeyPtrScratch.size());

    for(const auto& kv : s_orderedKeyPtrScratch)
    {
        RTSectionAS* section = kv.second;
        if(
            section->blas == VK_NULL_HANDLE ||
            section->blasAddress == 0 ||
            section->vertexAddress == 0
        )
        {
            throw std::runtime_error(
                "Section AS map contains an incomplete entry"
            );
        }

        if(!ensureSectionVertexAddressSlot(*section))
        {
            s_orderedHadSlotFailure = true;
            continue;
        }

        writeSectionRoleSlot(*section);
        orderedSections.push_back(section);
        s_orderedSectionKeys.push_back(kv.first);
    }

    s_orderedSectionsCount = orderedSections.size();
    s_trackedOrderedBlasSerial = g_terrainBlasMutationSerial;
    s_pendingOrderedErasedTerrainKeys.clear();
    s_pendingOrderedUpsertedTerrainKeys.clear();
    s_pendingOrderedNeedsLodRescan = false;


        static bool s_lodCoverageClearedWhenEmpty = false;
        if(hasAnyLodInBlas)
        {
            s_lodCoverageClearedWhenEmpty = false;
            rebuildLodCoverage(
                orderedSections
            );
        }
        else if(!s_lodCoverageClearedWhenEmpty)
        {
            s_lodCoverageClearedWhenEmpty = true;
            rebuildLodCoverage({});
        }
    } // end of sectionSetChanged
    } // end of !usedIncrementalOrd

    rtxPreCmdAfterOrdered = std::chrono::steady_clock::now();


    constexpr size_t MAX_TLAS_CUSTOM_INDEX_COUNT =
        static_cast<size_t>(1u << 24u);


    if(
        orderedSections.size() >
        MAX_TLAS_CUSTOM_INDEX_COUNT
    )
    {
        throw std::runtime_error(
            "Section count exceeds instanceCustomIndex 24-bit capacity"
        );
    }


    static float s_tlasFrustumPlanes[5][4] = {};
    static bool s_tlasFrustumPlanesValid = false;
    s_tlasFrustumPlanesValid = false;

    static float s_tlasBasePlanes[6][4] = {};
    static bool s_tlasBasePlanesValid = false;
    s_tlasBasePlanesValid = false;
    {
        const CameraUBO* frustumUbo =
            g_cameraUboMapped != nullptr
                ? static_cast<const CameraUBO*>(g_cameraUboMapped)
                : nullptr;

        if(frustumUbo != nullptr)
        {
            float view[16];
            float proj[16];
            float viewProj[16];

            if(mat4Invert(frustumUbo->viewInverse, view) &&
               mat4Invert(frustumUbo->projInverse, proj))
            {
                mat4Mul(proj, view, viewProj);

                const float (*m)[4] =
                    reinterpret_cast<const float (*)[4]>(viewProj);
                float planes[5][4] = {
                    { m[0][3] + m[0][0], m[1][3] + m[1][0], m[2][3] + m[2][0], m[3][3] + m[3][0] },
                    { m[0][3] - m[0][0], m[1][3] - m[1][0], m[2][3] - m[2][0], m[3][3] - m[3][0] },
                    { m[0][3] + m[0][1], m[1][3] + m[1][1], m[2][3] + m[2][1], m[3][3] + m[3][1] },
                    { m[0][3] - m[0][1], m[1][3] - m[1][1], m[2][3] - m[2][1], m[3][3] - m[3][1] },
                    { m[0][3] + m[0][2], m[1][3] + m[1][2], m[2][3] + m[2][2], m[3][3] + m[3][2] },
                };

                bool allFinite = true;
                for(int p = 0; p < 5; ++p)
                {
                    const float len = std::sqrt(
                        planes[p][0] * planes[p][0] +
                        planes[p][1] * planes[p][1] +
                        planes[p][2] * planes[p][2]);

                    if(len > 1.0e-8f)
                    {
                        for(int k = 0; k < 4; ++k)
                        {
                            s_tlasFrustumPlanes[p][k] = planes[p][k] / len;
                            if(!std::isfinite(s_tlasFrustumPlanes[p][k]))
                            {
                                allFinite = false;
                            }
                        }
                    }
                    else
                    {
                        allFinite = false;
                    }
                }

                s_tlasFrustumPlanesValid = allFinite;

                float basePlanes[6][4];

                for(int k = 0; k < 4; ++k)
                {
                    basePlanes[0][k] = planes[0][k];
                    basePlanes[1][k] = planes[1][k];
                    basePlanes[2][k] = planes[2][k];
                    basePlanes[3][k] = planes[3][k];
                    basePlanes[4][k] = m[k][3] - m[k][2];
                    basePlanes[5][k] = planes[4][k];
                }

                bool baseFinite = allFinite;

                for(int p = 0; p < 6; ++p)
                {
                    const float len = std::sqrt(
                        basePlanes[p][0] * basePlanes[p][0] +
                        basePlanes[p][1] * basePlanes[p][1] +
                        basePlanes[p][2] * basePlanes[p][2]);

                    if(len > 1.0e-8f)
                    {
                        for(int k = 0; k < 4; ++k)
                        {
                            s_tlasBasePlanes[p][k] = basePlanes[p][k] / len;

                            if(!std::isfinite(s_tlasBasePlanes[p][k]))
                            {
                                baseFinite = false;
                            }
                        }
                    }
                    else
                    {
                        baseFinite = false;
                    }
                }

                s_tlasBasePlanesValid = baseFinite;
            }
        }
    }

    static float s_sunShadowKeepBasis[3][3] = {};
    static float s_sunShadowKeepCenter[3] = {};
    static bool s_sunShadowKeepValid = false;
    s_sunShadowKeepValid = false;
    {
        const CameraUBO* keepUbo =
            g_cameraUboMapped != nullptr
                ? static_cast<const CameraUBO*>(g_cameraUboMapped)
                : nullptr;

        if(keepUbo != nullptr)
        {
            const float phase = keepUbo->historyParamsPadding1;
            const float angle =
                (phase - std::floor(phase)) * 6.28318530718f;
            float sunX = std::cos(angle);
            float sunY = solarLatitudeCos() * std::sin(angle);
            float sunZ = solarLatitudeSin() * std::sin(angle);
            const float sunLen =
                std::sqrt(sunX * sunX + sunY * sunY + sunZ * sunZ);

            if(sunLen > 1.0e-8f)
            {
                sunX /= sunLen;
                sunY /= sunLen;
                sunZ /= sunLen;
                if(sunY < 0.0f)
                {
                    sunX = -sunX;
                    sunY = -sunY;
                    sunZ = -sunZ;
                }

                float rightX;
                float rightY;
                float rightZ;
                if(std::fabs(sunY) > 0.99f)
                {
                    rightX = 0.0f;
                    rightY = -sunZ;
                    rightZ = sunY;
                }
                else
                {
                    rightX = sunZ;
                    rightY = 0.0f;
                    rightZ = -sunX;
                }

                const float rightLen = std::sqrt(
                    rightX * rightX + rightY * rightY + rightZ * rightZ);

                if(rightLen > 1.0e-8f)
                {
                    rightX /= rightLen;
                    rightY /= rightLen;
                    rightZ /= rightLen;

                    float upX = sunY * rightZ - sunZ * rightY;
                    float upY = sunZ * rightX - sunX * rightZ;
                    float upZ = sunX * rightY - sunY * rightX;
                    const float upLen =
                        std::sqrt(upX * upX + upY * upY + upZ * upZ);

                    if(upLen > 1.0e-8f)
                    {
                        upX /= upLen;
                        upY /= upLen;
                        upZ /= upLen;

                        for(int axis = 0; axis < 3; ++axis)
                        {
                            s_sunShadowKeepCenter[axis] =
                                keepUbo->viewInverse[12 + axis];
                        }

                        s_sunShadowKeepBasis[0][0] = rightX;
                        s_sunShadowKeepBasis[0][1] = rightY;
                        s_sunShadowKeepBasis[0][2] = rightZ;
                        s_sunShadowKeepBasis[1][0] = upX;
                        s_sunShadowKeepBasis[1][1] = upY;
                        s_sunShadowKeepBasis[1][2] = upZ;
                        s_sunShadowKeepBasis[2][0] = sunX;
                        s_sunShadowKeepBasis[2][1] = sunY;
                        s_sunShadowKeepBasis[2][2] = sunZ;
                        s_sunShadowKeepValid = true;
                    }
                }
            }
        }
    }

    static float s_casterPlanes[13][4] = {};
    static int s_casterPlaneCount = 0;
    s_casterPlaneCount = 0;

    if(s_tlasBasePlanesValid && s_sunShadowKeepValid)
    {
        const float* light = s_sunShadowKeepBasis[2];

        bool isBack[6] = { false, false, false, false, false, false };

        for(int p = 0; p < 6; ++p)
        {
            const float dot =
                s_tlasBasePlanes[p][0] * light[0] +
                s_tlasBasePlanes[p][1] * light[1] +
                s_tlasBasePlanes[p][2] * light[2];

            isBack[p] = dot > 0.0f;

            if(dot >= 0.0f && s_casterPlaneCount < 13)
            {
                for(int k = 0; k < 4; ++k)
                {
                    s_casterPlanes[s_casterPlaneCount][k] =
                        s_tlasBasePlanes[p][k];
                }

                s_casterPlaneCount += 1;
            }
        }

        static const int kNeighborPlanes[3][4] =
        {
            { 2, 3, 4, 5 },
            { 0, 1, 4, 5 },
            { 0, 1, 2, 3 },
        };

        for(int p = 0; p < 6; ++p)
        {
            if(!isBack[p])
            {
                continue;
            }

            for(int n = 0; n < 4; ++n)
            {
                const int front = kNeighborPlanes[p >> 1][n];

                if(isBack[front] || s_casterPlaneCount >= 13)
                {
                    continue;
                }

                const float* backPlane = s_tlasBasePlanes[p];
                const float* frontPlane = s_tlasBasePlanes[front];

                const float ix =
                    backPlane[1] * frontPlane[2] - backPlane[2] * frontPlane[1];
                const float iy =
                    backPlane[2] * frontPlane[0] - backPlane[0] * frontPlane[2];
                const float iz =
                    backPlane[0] * frontPlane[1] - backPlane[1] * frontPlane[0];

                const float intersectionLenSq = ix * ix + iy * iy + iz * iz;

                if(intersectionLenSq < 1.0e-12f)
                {
                    continue;
                }

                float nx = iy * light[2] - iz * light[1];
                float ny = iz * light[0] - ix * light[2];
                float nz = ix * light[1] - iy * light[0];

                const float normalLen = std::sqrt(nx * nx + ny * ny + nz * nz);

                if(normalLen < 1.0e-8f)
                {
                    continue;
                }

                nx /= normalLen;
                ny /= normalLen;
                nz /= normalLen;

                const float ixbX = iy * backPlane[2] - iz * backPlane[1];
                const float ixbY = iz * backPlane[0] - ix * backPlane[2];
                const float ixbZ = ix * backPlane[1] - iy * backPlane[0];

                const float fxiX = frontPlane[1] * iz - frontPlane[2] * iy;
                const float fxiY = frontPlane[2] * ix - frontPlane[0] * iz;
                const float fxiZ = frontPlane[0] * iy - frontPlane[1] * ix;

                const float invLenSq = 1.0f / intersectionLenSq;

                const float pointX =
                    (ixbX * (-frontPlane[3]) + fxiX * (-backPlane[3])) * invLenSq;
                const float pointY =
                    (ixbY * (-frontPlane[3]) + fxiY * (-backPlane[3])) * invLenSq;
                const float pointZ =
                    (ixbZ * (-frontPlane[3]) + fxiZ * (-backPlane[3])) * invLenSq;

                const float w = -(nx * pointX + ny * pointY + nz * pointZ);

                if(!std::isfinite(w))
                {
                    continue;
                }

                s_casterPlanes[s_casterPlaneCount][0] = nx;
                s_casterPlanes[s_casterPlaneCount][1] = ny;
                s_casterPlanes[s_casterPlaneCount][2] = nz;
                s_casterPlanes[s_casterPlaneCount][3] = w;
                s_casterPlaneCount += 1;
            }
        }
    }

    // ------------------------------------------------------------------
    // 2026-11-06：驱逐扫描按帧节流。
    //
    // 这段是 O(全部段) 的全表扫描：遍历 g_sectionBLAS（本局约 2000~2900 段）、
    // 每段解 spatialKey 求中心、过太阳阴影保留盒（9 次乘加）、再过视锥 5 平面，
    // 然后 sort 候选、remove_if 有序表、遍历 BLAS 逐条 retire。
    // 实测（16 区块跑图，[RT GEOMETRY SLOW] 92 个慢帧）单次 evict = 5.03ms，
    // p90 9.81ms，max 15.43ms —— 是 tail 里最大的一块。
    //
    // 而它只在 VRAM 超预算时才有意义，且 governor 自身是按
    // VRAM_GOVERNOR_SAMPLE_TICKS = 30 采样的。每次 rebuild 都扫一遍纯属浪费，
    // 这里按帧节流（默认 4 帧一次）：超预算时的响应仍比采样周期快一个数量级。
    // ORION_VRAM_EVICT_INTERVAL=1 回到逐帧（A/B 用）。
    // ------------------------------------------------------------------
    static const uint32_t sEvictInterval = []()
    {
        const char* raw = std::getenv("ORION_VRAM_EVICT_INTERVAL");

        if(raw == nullptr || raw[0] == '\0')
        {
            // 2026-11-12：4 -> 8。实测单次驱逐 ~10 ms（11 段的小场景也一样，因为它是
            // O(全部段) 的扫描），4 帧一次折合 ~2.5 ms/帧，占轻量图单帧的 15%。
            // 而 VRAM governor 自己是 30 tick 采样一次，8 帧的响应仍远快于它。
            // 需要更激进回收时：ORION_VRAM_EVICT_INTERVAL=1/2/4 现场可调。
            return 8u;
        }

        const int parsed = std::atoi(raw);

        if(parsed < 1)
        {
            return 1u;
        }

        return static_cast<uint32_t>(parsed > 64 ? 64 : parsed);
    }();
    static uint32_t sEvictTick = 0u;

    const bool evictDue =
        sEvictInterval <= 1u ||
        ((sEvictTick++ % sEvictInterval) == 0u);

    // ------------------------------------------------------------------
    // 2026-11-06：段数/距离驱动的驱逐（不再只等 VRAM over）。
    //
    // 实测（16 区块跑图）：显存只到 65%（vramUsedMB=4646/7180）⇒ over 永不成立
    // ⇒ 跑过的 Section 永久留在 BLAS/TLAS 里 ⇒ meshSec 1280→5437、
    // geometry 段 0.78→5.59ms、fps 165→29。
    //
    // 这里补一条与显存无关的判据：段数超过上限时，用固定保留半径驱逐最远的段。
    // 非 over 路径**不缩**太阳阴影保留盒（shadowKeepScale=1）：那条收缩是为
    // 了压显存，正常运行时缩了会漏光（见下方 2026-11-03 的注释）。
    //
    // ORION_SECTION_MAX_COUNT   段数上限（默认 4000；=0 关闭）
    // ORION_SECTION_KEEP_RADIUS 保留半径（默认 384 格）
    // ------------------------------------------------------------------
    static const size_t sSectionMaxCount = []()
    {
        const char* raw = std::getenv("ORION_SECTION_MAX_COUNT");

        if(raw == nullptr || raw[0] == '\0')
        {
            // 2026-11-06b：默认关闭。
            // 实测 16 区块视野内的真实段数就是 ~6000（33x33 chunk x 每 chunk 数个
            // 垂直 Section），4000 上限让系统永远超限 ⇒ 每 4 帧全表扫 6000 段 +
            // 持续驱逐/重建（asRetireN 1130→2519、upWaitMs 12.8→19.2、fps 69.6→47.6）。
            // 只在"段数异常增长"的场景（例如传送/维度切换残留）用 env 手动开启。
            return static_cast<size_t>(0u);
        }

        const long parsed = std::atol(raw);

        return parsed > 0
            ? static_cast<size_t>(parsed)
            : static_cast<size_t>(0u);
    }();
    static const float sSectionKeepRadius = []()
    {
        const char* raw = std::getenv("ORION_SECTION_KEEP_RADIUS");

        if(raw == nullptr || raw[0] == '\0')
        {
            return 384.0f;
        }

        const double parsed = std::atof(raw);

        return parsed > 16.0 ? static_cast<float>(parsed) : 384.0f;
    }();

    const bool sectionCountPressure =
        sSectionMaxCount > 0u &&
        orderedSections.size() > sSectionMaxCount;

    // 2026-11-06c：驱逐饱和保护。
    // 被驱逐进 nonResident 的段已经远多于还活着的段时，继续驱逐只会清空视野
    // （实测 nonResident 4637 / blas 2038 ⇒ 大片区块在 RT 里不可见），而释放的
    // 显存可以忽略（BLAS 合计 144MB）。此时停止驱逐，等 rehydrate 或手工降画质。
    // ORION_NONRESIDENT_GUARD=0 关闭该保护。
    static const size_t sNonResidentGuard = []()
    {
        const char* raw = std::getenv("ORION_NONRESIDENT_GUARD");

        if(raw == nullptr || raw[0] == '\0')
        {
            return static_cast<size_t>(3000u);
        }

        const long parsed = std::atol(raw);

        return parsed >= 0
            ? static_cast<size_t>(parsed)
            : static_cast<size_t>(3000u);
    }();

    // 2026-12-16 Single-Digit FPS Fix: Hard emergency VRAM ceiling (>=94% budget)
    // overrides the 3000 nonResident soft guard so VRAM never crosses 100% into WDDM PCIe paging.
    static constexpr bool kVRAM_EMERGENCY_CEILING_OPT = true;
    const double curVramRatio =
        (g_vramGovernor.budgetMb > 0.0)
            ? (g_vramGovernor.usedMb / g_vramGovernor.budgetMb)
            : 0.0;
    const bool vramEmergency =
        kVRAM_EMERGENCY_CEILING_OPT && (curVramRatio >= 0.94);
    const bool vramCritical =
        kVRAM_EMERGENCY_CEILING_OPT && (curVramRatio >= 0.98);

    const bool nonResidentSaturated =
        !vramEmergency &&
        sNonResidentGuard > 0u &&
        g_nonResidentSections.size() > sNonResidentGuard;

    if(vramGovernorMode() >= 2 &&
       (g_vramGovernor.over || vramEmergency || sectionCountPressure) &&
       evictDue &&
       !nonResidentSaturated &&
       !orderedSections.empty())
    {
        constexpr float VRAM_EVICT_SHRINK_RADIUS = 0.25f;
        // 2026-11-03：0.40 → 0.25。这个系数只缩**太阳阴影保留盒**，而 rgen 的
        // 太阳可见性射线（shadowRayCap = 160 格，rt_test.rgen:23947）长度不变。
        // 0.40 ⇒ 盒只剩 ±96 格：96~160 格内本该挡住太阳的墙/山被驱逐出 TLAS，
        // 射线一律 miss ⇒ 低太阳角时长影整段消失、墙面被判受光（"阳光穿墙"）。
        // 0.25 ⇒ ±120 格，漏光带从 64 格缩到 40 格，且只多保留一圈 Section。
        constexpr float VRAM_EVICT_SHRINK_SHADOW = 0.25f;

        const double overRatio = curVramRatio;

        const float overageT = 1.0f;

        (void)overRatio;

        // 非 over（段数驱动）时用固定的保留半径，且不缩阴影盒。
        float keepRadius = (g_vramGovernor.over || vramEmergency)
            ? vramEvictKeepRadius() *
                  (1.0f - VRAM_EVICT_SHRINK_RADIUS * overageT)
            : sSectionKeepRadius;
        if(vramEmergency)
        {
            keepRadius = std::min(keepRadius, 144.0f);
        }
        const float evictRadius = keepRadius * VRAM_EVICT_HYSTERESIS;
        const float evictRadiusSq = evictRadius * evictRadius;

        const float shadowKeepScale = (g_vramGovernor.over || vramEmergency)
            ? (1.0f - VRAM_EVICT_SHRINK_SHADOW * overageT)
            : 1.0f;

        const CameraUBO* evictUbo =
            g_cameraUboMapped != nullptr
                ? static_cast<const CameraUBO*>(g_cameraUboMapped)
                : nullptr;

        const float playerX = evictUbo ? evictUbo->playerX : 0.0f;
        const float playerY = evictUbo ? evictUbo->playerY : 0.0f;
        const float playerZ = evictUbo ? evictUbo->playerZ : 0.0f;

        struct VramEvictCandidate
        {
            uint64_t spatialKey = 0u;
            float distanceSq = 0.0f;
        };

        // 2026-11-12：evict 内部分段打点（只计时）。
        const std::chrono::steady_clock::time_point evictBlockStart =
            std::chrono::steady_clock::now();

        // 2026-11-06：候选容器改成静态复用。
        // 段数驱动驱逐让这段每 4 帧就跑一次，每次重建 ~4000 个哈希节点
        // 纯属浪费；clear() 保留 bucket，后续插入不再分配。
        // rebuildWorldGeometry 只在渲染线程调用，无需加锁。
        static std::vector<VramEvictCandidate> candidates;
        static std::unordered_set<uint64_t> seen;

        candidates.clear();
        candidates.reserve(g_sectionBLAS.size());
        seen.clear();

        {
            for(const auto& entry : g_sectionBLAS)
            {
                const uint64_t spatialKey =
                    entry.second.sectionKey & SPATIAL_SECTION_KEY_MASK;

                if(!seen.insert(spatialKey).second)
                {
                    continue;
                }

                if(!vramWorldHeightSection(spatialKey))
                {
                    continue;
                }

                float centerX = 0.0f;
                float centerY = 0.0f;
                float centerZ = 0.0f;
                vramSectionCenterFromSpatialKey(
                    spatialKey,
                    centerX,
                    centerY,
                    centerZ
                );

                const float dx = centerX - playerX;
                const float dy = centerY - playerY;
                const float dz = centerZ - playerZ;
                const float distanceSq = dx * dx + dy * dy + dz * dz;

                if(distanceSq <= evictRadiusSq)
                {
                    continue;
                }

                if(s_sunShadowKeepValid)
                {
                    constexpr float SECTION_HALF_DIAGONAL = 13.8564f;

                    const float keepX = centerX - s_sunShadowKeepCenter[0];
                    const float keepY = centerY - s_sunShadowKeepCenter[1];
                    const float keepZ = centerZ - s_sunShadowKeepCenter[2];

                    const bool insideKeepBox =
                        std::fabs(keepX * s_sunShadowKeepBasis[0][0] +
                            keepY * s_sunShadowKeepBasis[0][1] +
                            keepZ * s_sunShadowKeepBasis[0][2]) <=
                                SUN_SHADOW_EXTENT_XY * shadowKeepScale +
                                    SECTION_HALF_DIAGONAL &&
                        std::fabs(keepX * s_sunShadowKeepBasis[1][0] +
                            keepY * s_sunShadowKeepBasis[1][1] +
                            keepZ * s_sunShadowKeepBasis[1][2]) <=
                                SUN_SHADOW_EXTENT_XY * shadowKeepScale +
                                    SECTION_HALF_DIAGONAL &&
                        std::fabs(keepX * s_sunShadowKeepBasis[2][0] +
                            keepY * s_sunShadowKeepBasis[2][1] +
                            keepZ * s_sunShadowKeepBasis[2][2]) <=
                                SUN_SHADOW_EXTENT_Z * shadowKeepScale +
                                    SECTION_HALF_DIAGONAL;

                    if(insideKeepBox)
                    {
                        continue;
                    }
                }

                if(!s_tlasFrustumPlanesValid)
                {
                    continue;
                }

                {
                    constexpr float SECTION_HALF_DIAGONAL = 13.8564f;
                    bool frustumOutside = false;

                    for(int plane = 0; plane < 5; ++plane)
                    {
                        const float planeDist =
                            s_tlasFrustumPlanes[plane][0] * centerX +
                            s_tlasFrustumPlanes[plane][1] * centerY +
                            s_tlasFrustumPlanes[plane][2] * centerZ +
                            s_tlasFrustumPlanes[plane][3];

                        if(planeDist < -SECTION_HALF_DIAGONAL)
                        {
                            frustumOutside = true;
                            break;
                        }
                    }

                    if(!frustumOutside &&
                       !(vramCritical && distanceSq > (288.0f * 288.0f)))
                    {
                        continue;
                    }
                }

                VramEvictCandidate candidate;
                candidate.spatialKey = spatialKey;
                candidate.distanceSq = distanceSq;
                candidates.push_back(candidate);
            }
        }

        const std::chrono::steady_clock::time_point evictScanEnd =
            std::chrono::steady_clock::now();

        const size_t evictCandidateCount = candidates.size();

        if(!candidates.empty())
        {
            std::sort(
                candidates.begin(),
                candidates.end(),
                [](const VramEvictCandidate& a, const VramEvictCandidate& b)
                {
                    return a.distanceSq > b.distanceSq;
                }
            );

            const std::chrono::steady_clock::time_point evictSortEnd =
                std::chrono::steady_clock::now();

            const size_t evictBatchCap = vramEmergency
                ? std::max<size_t>(vramEvictPerPass(), 64u)
                : vramEvictPerPass();
            const size_t evictQuota =
                std::min(candidates.size(), evictBatchCap);

            std::unordered_set<uint64_t> victims;
            victims.reserve(evictQuota);

            for(size_t index = 0u; index < evictQuota; ++index)
            {
                victims.insert(candidates[index].spatialKey);
            }

            for(const PendingSectionUpload& upload : pendingUploads)
            {
                if(upload.section != nullptr)
                {
                    victims.erase(
                        upload.section->sectionKey & SPATIAL_SECTION_KEY_MASK
                    );
                }
            }

            for(const RTSectionAS* queuedSection : sectionsNeedingBuild)
            {
                if(queuedSection != nullptr)
                {
                    victims.erase(
                        queuedSection->sectionKey & SPATIAL_SECTION_KEY_MASK
                    );
                }
            }

            const std::chrono::steady_clock::time_point evictVictimsEnd =
                std::chrono::steady_clock::now();

            const size_t evictVictimCount = victims.size();

            if(s_orderedSectionKeys.size() == orderedSections.size())
            {
                size_t writeIdx = 0u;
                for(size_t readIdx = 0u; readIdx < s_orderedSectionKeys.size(); ++readIdx)
                {
                    if(victims.count(
                           s_orderedSectionKeys[readIdx] & SPATIAL_SECTION_KEY_MASK) == 0u)
                    {
                        if(writeIdx != readIdx)
                        {
                            s_orderedSectionKeys[writeIdx] = s_orderedSectionKeys[readIdx];
                            orderedSections[writeIdx] = orderedSections[readIdx];
                        }
                        ++writeIdx;
                    }
                }
                s_orderedSectionKeys.resize(writeIdx);
                orderedSections.resize(writeIdx);
            }
            else
            {
                orderedSections.erase(
                    std::remove_if(
                        orderedSections.begin(),
                        orderedSections.end(),
                        [&victims](const RTSectionAS* section)
                        {
                            return victims.count(
                                section->sectionKey & SPATIAL_SECTION_KEY_MASK) != 0u;
                        }
                    ),
                    orderedSections.end()
                );
            }
            s_orderedSectionsCount = orderedSections.size();

            const std::chrono::steady_clock::time_point evictRemoveEnd =
                std::chrono::steady_clock::now();

            for(auto it = g_sectionBLAS.begin(); it != g_sectionBLAS.end();)
            {
                if(victims.count(
                       it->second.sectionKey & SPATIAL_SECTION_KEY_MASK) != 0u)
                {
                    if(isDynamicSpatialKey(it->first))
                    {
                        s_trackedDynamicBlasKeys.erase(it->first);
                    }
                    else
                    {
                        ++g_terrainBlasMutationSerial;
                        ++s_trackedOrderedBlasSerial;
                        s_pendingOrderedErasedTerrainKeys.erase(it->first);
                        s_pendingOrderedUpsertedTerrainKeys.erase(it->first);
                        if(isLodBlasSectionKey(it->first))
                        {
                            s_pendingOrderedNeedsLodRescan = true;
                        }
                    }
                    retireSectionAS(it->second);
                    it = g_sectionBLAS.erase(it);
                    g_sectionBlasTopologyVersion.fetch_add(1u, std::memory_order_relaxed);
                }
                else
                {
                    ++it;
                }
            }
            if(!victims.empty())
            {
                s_cachedTerrainInstancesValid = false;
            }

            for(const uint64_t spatialKey : victims)
            {
                g_nonResidentSections.insert(spatialKey);
            }

            g_vramEvictedSections += victims.size();

            {
                const std::chrono::steady_clock::time_point evictEnd =
                    std::chrono::steady_clock::now();

                const auto evictSegMs =
                    [](const std::chrono::steady_clock::time_point& from,
                       const std::chrono::steady_clock::time_point& to)
                    {
                        return std::chrono::duration<double, std::milli>(
                            to - from
                        ).count();
                    };

                const double evictTotalMs =
                    evictSegMs(evictBlockStart, evictEnd);

                if(evictTotalMs >= 3.0)
                {
                    RTLogFlushed(
                        "[RT EVICT BREAKDOWN] frame=" +
                        std::to_string(g_perfL10FrameSerial) +
                        " totalMs=" + std::to_string(evictTotalMs) +
                        " scanMs=" + std::to_string(
                            evictSegMs(evictBlockStart, evictScanEnd)) +
                        " sortMs=" + std::to_string(
                            evictSegMs(evictScanEnd, evictSortEnd)) +
                        " victimsMs=" + std::to_string(
                            evictSegMs(evictSortEnd, evictVictimsEnd)) +
                        " removeMs=" + std::to_string(
                            evictSegMs(evictVictimsEnd, evictRemoveEnd)) +
                        " retireMs=" + std::to_string(
                            evictSegMs(evictRemoveEnd, evictEnd)) +
                        " candidates=" + std::to_string(evictCandidateCount) +
                        " victims=" + std::to_string(evictVictimCount) +
                        " sections=" + std::to_string(g_sectionBLAS.size())
                    );
                }
            }
        }
    }


    rtxPreCmdAfterEvict = std::chrono::steady_clock::now();

    // 2026-11-07k：跨帧复用。段数 5500 时这个 vector 是 5500×64B ≈ 352KB，
    // 原本每帧 malloc/free 一次。
    static std::vector<VkAccelerationStructureInstanceKHR> instances;
    instances.clear();
    uint32_t activeWaterSectionCount = 0u;
    float activeMaxTopY = -1000.0f;

    static std::vector<uint64_t> s_regionBuildsThisFrame;
    s_regionBuildsThisFrame.clear();

    if(orderedSections.empty())
    {
        if(!s_regionBlasMap.empty())
        {
            retireAllRegionBLASes();
        }
        VkAccelerationStructureInstanceKHR inactive{};

        inactive.transform.matrix[0][0] = 1.0f;
        inactive.transform.matrix[1][1] = 1.0f;
        inactive.transform.matrix[2][2] = 1.0f;

        inactive.instanceCustomIndex = 0u;
        inactive.mask = 0u;

        inactive.instanceShaderBindingTableRecordOffset =
            0u;

        inactive.flags =
            VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR |
            VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR;

        inactive.accelerationStructureReference =
            0;


        instances.push_back(
            inactive
        );
    }
    else
    {
        instances.reserve(
            orderedSections.size()
        );

        RTXMarkPhase("geometry:instances");

        const int tlasCullModeValue = tlasCullMode();
        const int cullDistanceLane = g_tlasCullDistance.load();
        const int cullMarginLane = g_tlasFrustumCullMargin.load();
        const bool cullKeepBoxEnabled = tlasKeepBoxEnabled();
        const float cullNearGuardBlocks = tlasNearGuardBlocks();

        const bool cullDistanceActive =
            cullDistanceLane > 0 &&
            (tlasCullModeValue < 0 ||
             tlasCullModeValue == 1 ||
             tlasCullModeValue == 3 ||
             tlasCullModeValue == 4);

        const bool cullViewFrustumActive =
            s_tlasFrustumPlanesValid &&
            (tlasCullModeValue < 0
                ? cullMarginLane > 0
                : (tlasCullModeValue == 2 || tlasCullModeValue == 3));

        const bool cullCasterFrustumActive =
            s_casterPlaneCount > 0 &&
            tlasCullModeValue == 4;

        const bool cullPrimaryMaskActive = tlasCullModeValue == 5;
        static int s_cullPrimaryMaskedCount = 0;

        const float effectiveCullMargin =
            (cullMarginLane > 0)
                ? static_cast<float>(cullMarginLane)
                : (cullCasterFrustumActive ? 24.0f : 0.0f);
        const float cullSphereRadius =
            13.8564f + effectiveCullMargin;

        if(tlasCullModeValue >= 2)
        {
            const CameraUBO* cullCamUbo =
                g_cameraUboMapped != nullptr
                    ? static_cast<const CameraUBO*>(g_cameraUboMapped)
                    : nullptr;
            if(cullCamUbo != nullptr)
            {
                const float fx = -cullCamUbo->viewInverse[8];
                const float fy = -cullCamUbo->viewInverse[9];
                const float fz = -cullCamUbo->viewInverse[10];
                const float fLen = std::sqrt(fx * fx + fy * fy + fz * fz);
                if(fLen > 1.0e-6f)
                {
                    g_lastTlasCullForward[0] = fx / fLen;
                    g_lastTlasCullForward[1] = fy / fLen;
                    g_lastTlasCullForward[2] = fz / fLen;
                    g_lastTlasCullPos[0] = cullCamUbo->viewInverse[12];
                    g_lastTlasCullPos[1] = cullCamUbo->viewInverse[13];
                    g_lastTlasCullPos[2] = cullCamUbo->viewInverse[14];
                    g_lastTlasCullValid = true;
                }
            }
        }

        static bool s_tlasCullModeLogged = false;

        if(tlasCullModeValue >= 0 && !s_tlasCullModeLogged)
        {
            s_tlasCullModeLogged = true;

            RTLog(
                std::string("[TLAS CULL] mode=") +
                std::to_string(tlasCullModeValue) +
                " distanceLane=" + std::to_string(cullDistanceLane) +
                " marginLane=" + std::to_string(cullMarginLane) +
                " casterPlanes=" + std::to_string(s_casterPlaneCount) +
                " radius=" + std::to_string(cullSphereRadius) +
                " keepBox=" + std::to_string(cullKeepBoxEnabled ? 1 : 0) +
                " nearGuard=" + std::to_string(
                    static_cast<int>(cullNearGuardBlocks))
            );
        }

        const int visCullMode = visibleSectionCullMode();

        static std::vector<uint64_t> s_visibleSectionKeysLocal;
        static uint64_t s_cachedVisKeysRev = ~0ull;
        static uint64_t s_cachedVisKeysHash = 0xcbf29ce484222325ull;
        static int s_visCullCandidateCount = 0;

        if(visCullMode > 0)
        {
            const uint64_t visRev = g_visibleSectionKeysRevision.load(std::memory_order_acquire);
            if(!kROUTE1_GEOM_CPU_ZERO_BUBBLE_OPT || visRev != s_cachedVisKeysRev)
            {
                {
                    std::lock_guard<std::mutex> visLock(g_visibleSectionKeysMutex);
                    s_visibleSectionKeysLocal.assign(
                        g_visibleSectionKeys.begin(),
                        g_visibleSectionKeys.end()
                    );
                }
                uint64_t vh = mixU64(0xcbf29ce484222325ull, s_visibleSectionKeysLocal.size());
                for(const uint64_t vk : s_visibleSectionKeysLocal)
                {
                    vh = mixU64(vh, vk);
                }
                s_cachedVisKeysHash = vh;
                s_cachedVisKeysRev = visRev;
            }
        }
        else if(!s_visibleSectionKeysLocal.empty())
        {
            s_visibleSectionKeysLocal.clear();
            s_cachedVisKeysRev = ~0ull;
            s_cachedVisKeysHash = 0xcbf29ce484222325ull;
        }


        static int diagBandCount[7] = {};
        static uint64_t diagBandTriangles[7] = {};
        static uint64_t diagTotalTriangles = 0;
        static int diagCulledCount = 0;
        static int diagFrustumCulled = 0;
        static int diagCasterCulled = 0;
        static std::chrono::steady_clock::time_point diagLastPrint{};
        static bool diagLastPrintValid = false;
        const int diagCullLimit = g_tlasCullDistance.load();
        const CameraUBO* diagUbo =
            g_cameraUboMapped != nullptr
                ? static_cast<const CameraUBO*>(g_cameraUboMapped)
                : nullptr;
        const float diagCenterX = diagUbo ? diagUbo->playerX : 0.0f;
        const float diagCenterZ = diagUbo ? diagUbo->playerZ : 0.0f;
        const float diagCenterY = diagUbo ? diagUbo->playerY : 0.0f;
        const bool entityInstancesEmpty = g_entityMeshInstances.empty();

        updateAndScheduleRegionBLASes(
            orderedSections,
            sectionsNeedingBuild,
            entityInstancesEmpty,
            s_regionBuildsThisFrame);

        uint64_t terrainCullFingerprint = 0xcbf29ce484222325ull;
        terrainCullFingerprint = mixU64(terrainCullFingerprint, s_regionBlasVersion);
        terrainCullFingerprint = mixU64(terrainCullFingerprint, static_cast<uint64_t>(tlasCullModeValue));
        terrainCullFingerprint = mixU64(terrainCullFingerprint, static_cast<uint64_t>(cullDistanceLane));
        terrainCullFingerprint = mixU64(terrainCullFingerprint, static_cast<uint64_t>(cullMarginLane));
        terrainCullFingerprint = mixU64(terrainCullFingerprint, cullKeepBoxEnabled ? 1ull : 0ull);
        terrainCullFingerprint = mixU64(terrainCullFingerprint, floatBitsU32(cullNearGuardBlocks));
        terrainCullFingerprint = mixU64(terrainCullFingerprint, static_cast<uint64_t>(visCullMode));
        terrainCullFingerprint = mixU64(terrainCullFingerprint, cullViewFrustumActive ? 1ull : 0ull);
        terrainCullFingerprint = mixU64(terrainCullFingerprint, cullCasterFrustumActive ? 1ull : 0ull);
        terrainCullFingerprint = mixU64(terrainCullFingerprint, cullPrimaryMaskActive ? 1ull : 0ull);
        terrainCullFingerprint = mixU64(terrainCullFingerprint, static_cast<uint64_t>(diagCullLimit));
        terrainCullFingerprint = mixU64(terrainCullFingerprint, g_dhRasterLodEnabled ? 1ull : 0ull);
        terrainCullFingerprint = mixU64(terrainCullFingerprint, floatBitsU32(g_dhFarFieldMode));
        if(visCullMode >= 2)
        {
            terrainCullFingerprint = mixU64(terrainCullFingerprint, s_cachedVisKeysHash);
        }
        if(cullKeepBoxEnabled && s_sunShadowKeepValid)
        {
            terrainCullFingerprint = mixU64(terrainCullFingerprint, 1ull);
            for(int axis = 0; axis < 3; ++axis)
            {
                terrainCullFingerprint = mixU64(terrainCullFingerprint, floatBitsU32(s_sunShadowKeepCenter[axis]));
                for(int j = 0; j < 3; ++j)
                {
                    terrainCullFingerprint = mixU64(terrainCullFingerprint, floatBitsU32(s_sunShadowKeepBasis[axis][j]));
                }
            }
        }
        if((cullPrimaryMaskActive || cullViewFrustumActive) && s_tlasFrustumPlanesValid)
        {
            terrainCullFingerprint = mixU64(terrainCullFingerprint, 2ull);
            for(int p = 0; p < 5; ++p)
            {
                for(int k = 0; k < 4; ++k)
                {
                    terrainCullFingerprint = mixU64(terrainCullFingerprint, floatBitsU32(s_tlasFrustumPlanes[p][k]));
                }
            }
        }
        if(cullCasterFrustumActive)
        {
            terrainCullFingerprint = mixU64(terrainCullFingerprint, static_cast<uint64_t>(s_casterPlaneCount));
            for(int p = 0; p < s_casterPlaneCount; ++p)
            {
                for(int k = 0; k < 4; ++k)
                {
                    terrainCullFingerprint = mixU64(terrainCullFingerprint, floatBitsU32(s_casterPlanes[p][k]));
                }
            }
        }
        if(cullDistanceActive || cullNearGuardBlocks > 0.0f)
        {
            terrainCullFingerprint = mixU64(terrainCullFingerprint, floatBitsU32(diagCenterX));
            terrainCullFingerprint = mixU64(terrainCullFingerprint, floatBitsU32(diagCenterY));
            terrainCullFingerprint = mixU64(terrainCullFingerprint, floatBitsU32(diagCenterZ));
        }

        static std::vector<uint64_t> s_primaryTerrainChunksScratch;
        static std::vector<uint64_t> primarySections;
        const bool recordPrimaryTerrainChunks = true;
        auto emitSectionInstances =
            [&](const RTSectionAS& section,
                std::vector<VkAccelerationStructureInstanceKHR>& outInstances,
                uint32_t& outWaterCount,
                float& outMaxTopY)
        {
            if(kREGION_BLAS_MERGE_OPT &&
               !s_activeRegionMergedMemberKeys.empty() &&
               std::binary_search(
                   s_activeRegionMergedMemberKeys.begin(),
                   s_activeRegionMergedMemberKeys.end(),
                   section.sectionKey))
            {
                return;
            }

            float diagDistance = 0.0f;
            float diagHorizDistance = 0.0f;
            float sectionTopY = -1000.0f;
            bool sectionTopYValid = false;

            bool primaryMaskCull = false;

            {
                auto signExtend = [](uint64_t value, int bits) -> int {
                    const uint64_t mask = 1ull << (bits - 1);
                    return static_cast<int>((value ^ mask) - mask);
                };

                const uint64_t spatialKey =
                    section.sectionKey & SPATIAL_SECTION_KEY_MASK;

                const float sectionWorldX = static_cast<float>(
                    signExtend(spatialKey & 0x3FFFFFull, 22)) * 16.0f + 8.0f;
                const float sectionWorldZ = static_cast<float>(
                    signExtend((spatialKey >> 22) & 0x3FFFFFull, 22)) * 16.0f + 8.0f;
                const float sectionWorldY = static_cast<float>(
                    signExtend((spatialKey >> 44) & 0xFFFFull, 16)) * 16.0f + 8.0f;

                const float diagDx = sectionWorldX - diagCenterX;
                const float diagDy = sectionWorldY - diagCenterY;
                const float diagDz = sectionWorldZ - diagCenterZ;
                diagHorizDistance = kTLAS_GATHER_PREFETCH_OPT
                    ? std::sqrt(diagDx * diagDx + diagDz * diagDz)
                    : std::hypot(diagDx, diagDz);
                diagDistance = std::sqrt(
                    diagDx * diagDx + diagDy * diagDy + diagDz * diagDz);

                int diagBand =
                    diagDistance < 32.0f ? 0 :
                    diagDistance < 64.0f ? 1 :
                    diagDistance < 96.0f ? 2 :
                    diagDistance < 128.0f ? 3 :
                    diagDistance < 192.0f ? 4 :
                    diagDistance < 256.0f ? 5 : 6;

                diagBandCount[diagBand] += 1;
                diagBandTriangles[diagBand] += section.triangleCount;
                diagTotalTriangles += section.triangleCount;

                const int32_t diagSectionY =
                    static_cast<int32_t>(
                        (static_cast<uint32_t>(spatialKey >> 44) & 0xFFFFu) << 16) >> 16;
                const bool diagWorldHeightSection =
                    diagSectionY >= -64 && diagSectionY <= 512;
                if(diagWorldHeightSection)
                {
                    sectionTopY = sectionWorldY + 8.0f;
                    sectionTopYValid = true;
                }

                bool sunShadowKeepsSection = false;
                if(cullKeepBoxEnabled && s_sunShadowKeepValid)
                {
                    const float keepX =
                        sectionWorldX - s_sunShadowKeepCenter[0];
                    const float keepY =
                        sectionWorldY - s_sunShadowKeepCenter[1];
                    const float keepZ =
                        sectionWorldZ - s_sunShadowKeepCenter[2];
                    constexpr float SECTION_HALF_DIAGONAL = 13.8564f;

                    sunShadowKeepsSection =
                        std::fabs(keepX * s_sunShadowKeepBasis[0][0] +
                            keepY * s_sunShadowKeepBasis[0][1] +
                            keepZ * s_sunShadowKeepBasis[0][2]) <=
                                SUN_SHADOW_EXTENT_XY + SECTION_HALF_DIAGONAL &&
                        std::fabs(keepX * s_sunShadowKeepBasis[1][0] +
                            keepY * s_sunShadowKeepBasis[1][1] +
                            keepZ * s_sunShadowKeepBasis[1][2]) <=
                                SUN_SHADOW_EXTENT_XY + SECTION_HALF_DIAGONAL &&
                        std::fabs(keepX * s_sunShadowKeepBasis[2][0] +
                            keepY * s_sunShadowKeepBasis[2][1] +
                            keepZ * s_sunShadowKeepBasis[2][2]) <=
                                SUN_SHADOW_EXTENT_Z + SECTION_HALF_DIAGONAL;
                }

                const bool cullGuardKeepsSection =
                    cullNearGuardBlocks > 0.0f &&
                    diagDistance < cullNearGuardBlocks;

                if(cullPrimaryMaskActive &&
                   diagWorldHeightSection &&
                   !cullGuardKeepsSection &&
                   s_tlasFrustumPlanesValid)
                {
                    for(int plane = 0; plane < 5; ++plane)
                    {
                        const float planeDist =
                            s_tlasFrustumPlanes[plane][0] * sectionWorldX +
                            s_tlasFrustumPlanes[plane][1] * sectionWorldY +
                            s_tlasFrustumPlanes[plane][2] * sectionWorldZ +
                            s_tlasFrustumPlanes[plane][3];

                        if(planeDist < -cullSphereRadius)
                        {
                            primaryMaskCull = true;
                            break;
                        }
                    }
                }

                if(visCullMode > 0 &&
                   !s_visibleSectionKeysLocal.empty() &&
                   diagWorldHeightSection &&
                   !cullGuardKeepsSection)
                {
                    const bool visibleInGraph =
                        std::binary_search(
                            s_visibleSectionKeysLocal.begin(),
                            s_visibleSectionKeysLocal.end(),
                            spatialKey
                        );

                    if(!visibleInGraph)
                    {
                        s_visCullCandidateCount += 1;

                        if(visCullMode >= 2)
                        {
                            primaryMaskCull = true;
                        }
                    }
                }

                // 按水平 XZ 距离做 cullDist 裁剪，避免高空飞行时把低 1 段的河水 (sy=3, y=56)
                // 比正上方河岸 (sy=4, y=72) 提前 1 区块剔除而在河道交界留下棕色空缺带。
                if(diagWorldHeightSection && !sunShadowKeepsSection &&
                   !cullGuardKeepsSection &&
                   cullDistanceActive &&
                   diagHorizDistance > static_cast<float>(diagCullLimit))
                {
                    diagCulledCount += 1;
                    return;
                }

                if(diagWorldHeightSection && !sunShadowKeepsSection &&
                   !cullGuardKeepsSection &&
                   (cullViewFrustumActive || cullCasterFrustumActive))
                {
                    const float (*cullPlanes)[4] =
                        cullCasterFrustumActive
                            ? s_casterPlanes
                            : s_tlasFrustumPlanes;

                    const int cullPlaneCount =
                        cullCasterFrustumActive ? s_casterPlaneCount : 5;

                    bool frustumOutside = false;

                    for(int plane = 0; plane < cullPlaneCount; ++plane)
                    {
                        const float planeDist =
                            cullPlanes[plane][0] * sectionWorldX +
                            cullPlanes[plane][1] * sectionWorldY +
                            cullPlanes[plane][2] * sectionWorldZ +
                            cullPlanes[plane][3];

                        if(planeDist < -cullSphereRadius)
                        {
                            frustumOutside = true;
                            break;
                        }
                    }

                    if(frustumOutside)
                    {
                        if(cullCasterFrustumActive)
                        {
                            diagCasterCulled += 1;
                        }
                        else
                        {
                            diagFrustumCulled += 1;
                        }

                        return;
                    }
                }
            }


            VkAccelerationStructureInstanceKHR instance{};

            instance.transform.matrix[0][0] = 1.0f;
            instance.transform.matrix[1][1] = 1.0f;
            instance.transform.matrix[2][2] = 1.0f;

            instance.instanceCustomIndex =
                section.vertexAddressSlot;

            instance.mask =
                0xff;

            const uint64_t instanceSpatialKey =
                section.sectionKey &
                SPATIAL_SECTION_KEY_MASK;

            if(g_dhRasterLodEnabled &&
               isDhLodSpatialKey(instanceSpatialKey))
            {
                ++g_dhLodRasterTlasSkips;
                return;
            }

            if(g_dhFarFieldMode > 0.5f &&
               isDhLodSpatialKey(instanceSpatialKey))
            {
                instance.mask = 0xfe;
            }

            const uint64_t geometryClass =
                section.sectionKey & ~SPATIAL_SECTION_KEY_MASK;

            const bool lodSpatialKey =
                (section.sectionKey & VOXY_LOD_RESERVED_Y) == VOXY_LOD_RESERVED_Y;
            if(sectionTopYValid &&
               !lodSpatialKey &&
               !isDynamicSpatialKey(section.sectionKey) &&
               !isDhLodSpatialKey(instanceSpatialKey))
            {
                outMaxTopY = std::max(outMaxTopY, sectionTopY);
            }
            if(!lodSpatialKey && geometryClass == SECTION_AS_CLASS_ALPHA)
            {
                instance.mask = 0xfb;
            }

            if(geometryClass == SECTION_AS_CLASS_LOCAL_PLAYER)
            {
                instance.mask = 0x02;
            }

            if(geometryClass == SECTION_AS_CLASS_HAND)
            {
                instance.mask = 0x20u;
            }

            if(geometryClass == SECTION_AS_CLASS_PARTICLE)
            {
                instance.mask = 0xf7;
            }

            if(primaryMaskCull && geometryClass != SECTION_AS_CLASS_HAND)
            {
                instance.mask &= 0xfeu;
                s_cullPrimaryMaskedCount += 1;
            }

            if(geometryClass != SECTION_AS_CLASS_HAND)
            {
                instance.mask &= static_cast<uint8_t>(~0x30u);
            }
            // 2026-12-16 Single-Digit FPS Fix: Reserve bit 0x40 strictly for static world
            // geometry + glass/water (clear 0x40 on dynamic Entity/Particle/LocalPlayer/Hand).
            // All existing masks (0xcf/0xcd/0xff/0x18/0x08/0x02/0x20/0x01) are unaffected,
            // while caustic rayQueries using 0x40u hardware-cull dynamic entity BLASes!
            if(geometryClass == SECTION_AS_CLASS_ENTITY ||
               geometryClass == SECTION_AS_CLASS_PARTICLE ||
               geometryClass == SECTION_AS_CLASS_LOCAL_PLAYER ||
               geometryClass == SECTION_AS_CLASS_HAND)
            {
                instance.mask &= static_cast<uint8_t>(~0x40u);
            }

            if(geometryClass == SECTION_AS_CLASS_OPAQUE)
            {
                instance.instanceShaderBindingTableRecordOffset =
                    SBT_RECORD_OPAQUE;
            }
            else if(geometryClass == SECTION_AS_CLASS_OMM)
            {
                instance.instanceShaderBindingTableRecordOffset =
                    section.hasOpacityMicromap ? SBT_RECORD_OMM : SBT_RECORD_ALPHA;
            }
            else if(geometryClass == SECTION_AS_CLASS_OMM_LEAVES)
            {
                instance.mask = primaryMaskCull ? 0xc6u : 0xc7u;
                instance.instanceShaderBindingTableRecordOffset =
                    section.hasOpacityMicromap ? SBT_RECORD_OMM : SBT_RECORD_ALPHA;
            }
            else if(geometryClass == SECTION_AS_CLASS_WATER)
            {
                instance.instanceShaderBindingTableRecordOffset =
                    SBT_RECORD_WATER;
                ++outWaterCount;
            }
            else if(geometryClass == SECTION_AS_CLASS_ENTITY)
            {
                instance.instanceShaderBindingTableRecordOffset =
                    section.sectionKey == SLIME_SHELL_LAYER_KEY ? SBT_RECORD_ALPHA : SBT_RECORD_ENTITY;
            }
            else if(geometryClass == SECTION_AS_CLASS_LOCAL_PLAYER)
            {
                instance.instanceShaderBindingTableRecordOffset =
                    SBT_RECORD_ENTITY;
            }
            else if(geometryClass == SECTION_AS_CLASS_HAND)
            {
                instance.instanceShaderBindingTableRecordOffset =
                    SBT_RECORD_ENTITY;
            }
            else if(geometryClass == SECTION_AS_CLASS_PARTICLE)
            {
                instance.instanceShaderBindingTableRecordOffset =
                    SBT_RECORD_ENTITY;
            }
            else
            {
                instance.instanceShaderBindingTableRecordOffset =
                    SBT_RECORD_ALPHA;
            }

            const bool opaqueGeometry =
                geometryClass ==
                    SECTION_AS_CLASS_OPAQUE;

            const bool ommGeometry = section.hasOpacityMicromap;

            static constexpr bool kTLAS_LOD_FORCE_NO_OPAQUE = true;
            const bool forceNoOpaque =
                (!opaqueGeometry && !ommGeometry) ||
                (kTLAS_LOD_FORCE_NO_OPAQUE && lodSpatialKey);

            // Crossed plants have mirrored back faces. Keep primary-ray culling
            // stable across OMM budget/debounce fallback. LOD alpha shares class bits.
            const bool terrainCutout =
                !lodSpatialKey &&
                (geometryClass == SECTION_AS_CLASS_OMM ||
                 geometryClass == SECTION_AS_CLASS_OMM_LEAVES);

            instance.flags =
                (terrainCutout
                    ? 0u
                    : VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR) |
                (
                    forceNoOpaque
                        ? VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR
                        : 0u
                );

            instance.accelerationStructureReference =
                section.blasAddress;

            // 记录真正进入主射线 g_tlas（含仅被 visMode/primaryMaskCull 隐藏主射线但仍驻留的
            // 静态地形区块），供 Far-Field Voxel RT 精确掩码裁剪，杜绝近远空缺环或重叠砖块。
            if(recordPrimaryTerrainChunks &&
               ((instance.mask & 0x01u) != 0u || primaryMaskCull) &&
               (!cullDistanceActive || diagHorizDistance <= static_cast<float>(diagCullLimit) - 16.0f) &&
               !isDynamicSpatialKey(section.sectionKey) &&
               (section.sectionKey & VOXY_LOD_RESERVED_Y) != VOXY_LOD_RESERVED_Y &&
               sectionRoleOf(section) == SECTION_ROLE_TERRAIN &&
               (geometryClass == 0ull ||
                geometryClass == SECTION_AS_CLASS_OPAQUE ||
                geometryClass == SECTION_AS_CLASS_OMM ||
                geometryClass == SECTION_AS_CLASS_ALPHA ||
                geometryClass == SECTION_AS_CLASS_WATER ||
                geometryClass == SECTION_AS_CLASS_OMM_LEAVES))
            {
                const uint64_t sk = section.sectionKey & SPATIAL_SECTION_KEY_MASK;
                const uint32_t cxU = static_cast<uint32_t>(sectionKeyColumnX(sk));
                const uint32_t czU = static_cast<uint32_t>(sectionKeyColumnZ(sk));
                // Keep the legacy sample for A/B diagnostics only. Masked
                // instances and water/foliage alone cannot replace solid L0.
                if ((instance.mask & 1u) && (geometryClass == 0ull || geometryClass == SECTION_AS_CLASS_OPAQUE))
                    primarySections.push_back(sk);
                s_primaryTerrainChunksScratch.push_back(
                    (static_cast<uint64_t>(cxU) << 32u) | static_cast<uint64_t>(czU)
                );
            }

            if(geometryClass == SECTION_AS_CLASS_OMM_LEAVES)
            {
                outInstances.push_back(instance);
                VkAccelerationStructureInstanceKHR solidLeavesInstance = instance;
                solidLeavesInstance.mask = 0x10u;
                solidLeavesInstance.instanceShaderBindingTableRecordOffset =
                    SBT_RECORD_OPAQUE;
                solidLeavesInstance.flags =
                    VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR |
                    VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR |
                    (section.hasOpacityMicromap
                        ? VK_GEOMETRY_INSTANCE_DISABLE_OPACITY_MICROMAPS_EXT
                        : 0u);
                outInstances.push_back(solidLeavesInstance);
                return;
            }

            const auto instanceIt = entityInstancesEmpty
                ? g_entityMeshInstances.end()
                : g_entityMeshInstances.find(section.sectionKey);

            if(instanceIt != g_entityMeshInstances.end() &&
               instanceIt->second.size() >= 12u)
            {
                const size_t registeredCount =
                    instanceIt->second.size() / 12u;

                static bool sLoggedInstanceExpansion = false;
                if(!sLoggedInstanceExpansion)
                {
                    sLoggedInstanceExpansion = true;
                    RTLog(
                        "[INSTANCE] mesh key expanded to " +
                        std::to_string(registeredCount) + " instances"
                    );
                }

                for(size_t placedIndex = 0u;
                    placedIndex < registeredCount;
                    ++placedIndex)
                {
                    VkAccelerationStructureInstanceKHR placed = instance;
                    const float* const m =
                        instanceIt->second.data() + placedIndex * 12u;

                    placed.transform.matrix[0][0] = m[0];
                    placed.transform.matrix[0][1] = m[1];
                    placed.transform.matrix[0][2] = m[2];
                    placed.transform.matrix[0][3] = m[3];
                    placed.transform.matrix[1][0] = m[4];
                    placed.transform.matrix[1][1] = m[5];
                    placed.transform.matrix[1][2] = m[6];
                    placed.transform.matrix[1][3] = m[7];
                    placed.transform.matrix[2][0] = m[8];
                    placed.transform.matrix[2][1] = m[9];
                    placed.transform.matrix[2][2] = m[10];
                    placed.transform.matrix[2][3] = m[11];

                    outInstances.push_back(placed);
                }
            }
            else
            {
                outInstances.push_back(instance);
            }
        };

        auto emitRegionBlasInstances =
            [&](std::vector<VkAccelerationStructureInstanceKHR>& outInstances,
                uint32_t& outWaterCount,
                float& outMaxTopY)
        {
            if(!kREGION_BLAS_MERGE_OPT || s_regionBlasMap.empty())
            {
                return;
            }

            for(const auto& kv : s_regionBlasMap)
            {
                const RTRegionBLAS& reg = kv.second;
                if(reg.blasAddress == 0u || reg.members.empty())
                {
                    continue;
                }

                bool anyPassesDistAndFrustum = false;
                bool anyNearGuard = false;
                bool anyVisibleInGraph = false;
                bool anyFrontFrustum = false;

                for(const RegionMemberInfo& m : reg.members)
                {
                    const float dx = m.worldX - diagCenterX;
                    const float dy = m.worldY - diagCenterY;
                    const float dz = m.worldZ - diagCenterZ;
                    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
                    const float hDist = std::sqrt(dx * dx + dz * dz);

                    bool sunKeeps = false;
                    if(cullKeepBoxEnabled && s_sunShadowKeepValid)
                    {
                        const float kx = m.worldX - s_sunShadowKeepCenter[0];
                        const float ky = m.worldY - s_sunShadowKeepCenter[1];
                        const float kz = m.worldZ - s_sunShadowKeepCenter[2];
                        constexpr float kHalfDiag = 13.8564f;
                        sunKeeps =
                            std::fabs(kx * s_sunShadowKeepBasis[0][0] +
                                ky * s_sunShadowKeepBasis[0][1] +
                                kz * s_sunShadowKeepBasis[0][2]) <= SUN_SHADOW_EXTENT_XY + kHalfDiag &&
                            std::fabs(kx * s_sunShadowKeepBasis[1][0] +
                                ky * s_sunShadowKeepBasis[1][1] +
                                kz * s_sunShadowKeepBasis[1][2]) <= SUN_SHADOW_EXTENT_XY + kHalfDiag &&
                            std::fabs(kx * s_sunShadowKeepBasis[2][0] +
                                ky * s_sunShadowKeepBasis[2][1] +
                                kz * s_sunShadowKeepBasis[2][2]) <= SUN_SHADOW_EXTENT_Z + kHalfDiag;
                    }

                    const bool nearGuard = cullNearGuardBlocks > 0.0f && dist < cullNearGuardBlocks;
                    if(nearGuard)
                    {
                        anyNearGuard = true;
                    }

                    if(cullPrimaryMaskActive && !nearGuard && s_tlasFrustumPlanesValid)
                    {
                        bool inFront = true;
                        for(int p = 0; p < 5; ++p)
                        {
                            const float pd =
                                s_tlasFrustumPlanes[p][0] * m.worldX +
                                s_tlasFrustumPlanes[p][1] * m.worldY +
                                s_tlasFrustumPlanes[p][2] * m.worldZ +
                                s_tlasFrustumPlanes[p][3];
                            if(pd < -cullSphereRadius)
                            {
                                inFront = false;
                                break;
                            }
                        }
                        if(inFront)
                        {
                            anyFrontFrustum = true;
                        }
                    }
                    else
                    {
                        anyFrontFrustum = true;
                    }

                    if(visCullMode > 0 && !s_visibleSectionKeysLocal.empty() && !nearGuard)
                    {
                        if(std::binary_search(
                               s_visibleSectionKeysLocal.begin(),
                               s_visibleSectionKeysLocal.end(),
                               m.spatialKey))
                        {
                            anyVisibleInGraph = true;
                        }
                    }
                    else
                    {
                        anyVisibleInGraph = true;
                    }

                    bool memberCulled = false;
                    if(!sunKeeps && !nearGuard && cullDistanceActive &&
                       hDist > static_cast<float>(diagCullLimit))
                    {
                        memberCulled = true;
                    }
                    if(!memberCulled && !sunKeeps && !nearGuard &&
                       (cullViewFrustumActive || cullCasterFrustumActive))
                    {
                        const float (*cullPlanes)[4] =
                            cullCasterFrustumActive ? s_casterPlanes : s_tlasFrustumPlanes;
                        const int planeCount = cullCasterFrustumActive ? s_casterPlaneCount : 5;
                        for(int p = 0; p < planeCount; ++p)
                        {
                            const float pd =
                                cullPlanes[p][0] * m.worldX +
                                cullPlanes[p][1] * m.worldY +
                                cullPlanes[p][2] * m.worldZ +
                                cullPlanes[p][3];
                            if(pd < -cullSphereRadius)
                            {
                                memberCulled = true;
                                break;
                            }
                        }
                    }

                    if(!memberCulled)
                    {
                        anyPassesDistAndFrustum = true;
                        outMaxTopY = std::max(outMaxTopY, m.worldY + 8.0f);
                        const int band =
                            (dist < 32.0f) ? 0 :
                            (dist < 64.0f) ? 1 :
                            (dist < 96.0f) ? 2 :
                            (dist < 128.0f) ? 3 :
                            (dist < 192.0f) ? 4 :
                            (dist < 256.0f) ? 5 : 6;
                        diagBandCount[band] += 1;
                        diagBandTriangles[band] += m.triangleCount;
                        diagTotalTriangles += m.triangleCount;

                        if(recordPrimaryTerrainChunks &&
                           (!cullDistanceActive || hDist <= static_cast<float>(diagCullLimit) - 16.0f))
                        {
                            s_primaryTerrainChunksScratch.push_back(m.chunkColKey);
                        }
                    }
                    else
                    {
                        diagCulledCount += 1;
                    }
                }

                if(!anyPassesDistAndFrustum)
                {
                    continue;
                }

                bool regionPrimaryMaskCull = false;
                if(cullPrimaryMaskActive && !anyNearGuard && !anyFrontFrustum)
                {
                    regionPrimaryMaskCull = true;
                }
                if(visCullMode > 0 && !s_visibleSectionKeysLocal.empty() &&
                   !anyNearGuard && !anyVisibleInGraph)
                {
                    s_visCullCandidateCount += static_cast<int>(reg.members.size());
                    if(visCullMode >= 2)
                    {
                        regionPrimaryMaskCull = true;
                    }
                }

                VkAccelerationStructureInstanceKHR inst{};
                inst.transform.matrix[0][0] = 1.0f;
                inst.transform.matrix[1][1] = 1.0f;
                inst.transform.matrix[2][2] = 1.0f;
                inst.instanceCustomIndex = reg.baseSlot;
                inst.mask = (reg.geometryClass == SECTION_AS_CLASS_ALPHA) ? 0xfbu : 0xffu;
                if(regionPrimaryMaskCull)
                {
                    inst.mask &= 0xfeu;
                    s_cullPrimaryMaskedCount += 1;
                }
                inst.mask &= static_cast<uint8_t>(~0x30u);

                if(reg.geometryClass == SECTION_AS_CLASS_OPAQUE)
                {
                    inst.instanceShaderBindingTableRecordOffset = SBT_RECORD_OPAQUE;
                }
                else if(reg.geometryClass == SECTION_AS_CLASS_WATER)
                {
                    inst.instanceShaderBindingTableRecordOffset = SBT_RECORD_WATER;
                    outWaterCount += static_cast<uint32_t>(reg.members.size());
                }
                else if(reg.geometryClass == SECTION_AS_CLASS_OMM_LEAVES)
                {
                    inst.mask = regionPrimaryMaskCull ? 0xc6u : 0xc7u;
                    inst.instanceShaderBindingTableRecordOffset = SBT_RECORD_ALPHA;
                }
                else
                {
                    inst.instanceShaderBindingTableRecordOffset = SBT_RECORD_ALPHA;
                }

                const bool terrainCutout =
                    (reg.geometryClass == SECTION_AS_CLASS_OMM ||
                     reg.geometryClass == SECTION_AS_CLASS_OMM_LEAVES);
                const bool forceNoOpaque = !reg.opaqueGeometry;
                inst.flags =
                    (terrainCutout ? 0u : VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR) |
                    (forceNoOpaque ? VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR : 0u);
                inst.accelerationStructureReference = reg.blasAddress;

                outInstances.push_back(inst);
                if (recordPrimaryTerrainChunks && (inst.mask & 1u) &&
                    reg.geometryClass == SECTION_AS_CLASS_OPAQUE)
                {
                    for (const auto &member : reg.members)
                        primarySections.push_back(member.spatialKey);
                }

                if(reg.geometryClass == SECTION_AS_CLASS_OMM_LEAVES)
                {
                    VkAccelerationStructureInstanceKHR solidLeaves = inst;
                    solidLeaves.mask = 0x10u;
                    solidLeaves.instanceShaderBindingTableRecordOffset = SBT_RECORD_OPAQUE;
                    solidLeaves.flags =
                        VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR |
                        VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
                    outInstances.push_back(solidLeaves);
                }
            }
        };

        const bool canReuseTerrainInstances =
            s_cachedTerrainInstancesValid &&
            !forceReset &&
            !s_orderedHadSlotFailure &&
            entityInstancesEmpty &&
            g_terrainBlasMutationSerial == s_cachedTerrainInstBlasSerial &&
            terrainCullFingerprint == s_cachedTerrainInstCullFp &&
            !orderedSections.empty();

        if(canReuseTerrainInstances)
        {
            ++s_terrainInstCacheHits;
            s_dynamicInstancesScratch.clear();
            uint32_t dynWaterCount = 0u;
            float dynMaxTopY = -1000.0f;
            for(const RTSectionAS* dynSection : s_dynamicSectionsScratch)
            {
                emitSectionInstances(*dynSection, s_dynamicInstancesScratch, dynWaterCount, dynMaxTopY);
            }
            instances.reserve(
                s_cachedTerrainInstances.size() + s_dynamicInstancesScratch.size()
            );
            instances.assign(
                s_cachedTerrainInstances.begin(),
                s_cachedTerrainInstances.end()
            );
            instances.insert(
                instances.end(),
                s_dynamicInstancesScratch.begin(),
                s_dynamicInstancesScratch.end()
            );
            activeWaterSectionCount = s_cachedTerrainWaterCount + dynWaterCount;
            activeMaxTopY = s_cachedTerrainMaxTopY;
        }
        else if(!entityInstancesEmpty)
        {
            ++s_terrainInstCacheMisses;
            s_cachedTerrainInstancesValid = false;
            s_primaryTerrainChunksScratch.clear();
            primarySections.clear();
            for(size_t i = 0u, n = orderedSections.size(); i < n; ++i)
            {
                if(kTLAS_GATHER_PREFETCH_OPT &&
                   i + kTLAS_GATHER_PREFETCH_AHEAD < n)
                {
                    prefetchSectionAS(orderedSections[i + kTLAS_GATHER_PREFETCH_AHEAD]);
                }
                const RTSectionAS* section = orderedSections[i];
                emitSectionInstances(*section, instances, activeWaterSectionCount, activeMaxTopY);
            }
            emitRegionBlasInstances(instances, activeWaterSectionCount, activeMaxTopY);
            std::sort(instances.begin(), instances.end(), canonicalInstanceLess);
            {
                std::lock_guard<std::mutex> pLock(g_tlasPrimaryChunksMutex);
                g_tlasPrimaryTerrainChunkKeys = s_primaryTerrainChunksScratch;
                g_primaryLodSections = primarySections;
                g_tlasPrimaryChunksVersion.fetch_add(1u, std::memory_order_release);
            }
        }
        else
        {
            ++s_terrainInstCacheMisses;
            s_cachedTerrainInstances.clear();
            s_dynamicInstancesScratch.clear();
            s_primaryTerrainChunksScratch.clear();
            primarySections.clear();
            s_cachedTerrainWaterCount = 0u;
            s_cachedTerrainMaxTopY = -1000.0f;
            uint32_t dynWaterCount = 0u;
            float dynMaxTopY = -1000.0f;
            for(size_t i = 0u, n = orderedSections.size(); i < n; ++i)
            {
                if(kTLAS_GATHER_PREFETCH_OPT &&
                   i + kTLAS_GATHER_PREFETCH_AHEAD < n)
                {
                    prefetchSectionAS(orderedSections[i + kTLAS_GATHER_PREFETCH_AHEAD]);
                }
                const RTSectionAS* section = orderedSections[i];
                const bool isDynSection =
                    isDynamicSpatialKey(section->sectionKey);
                if(isDynSection)
                {
                    emitSectionInstances(*section, s_dynamicInstancesScratch, dynWaterCount, dynMaxTopY);
                }
                else
                {
                    emitSectionInstances(*section, s_cachedTerrainInstances, s_cachedTerrainWaterCount, s_cachedTerrainMaxTopY);
                }
            }
            emitRegionBlasInstances(s_cachedTerrainInstances, s_cachedTerrainWaterCount, s_cachedTerrainMaxTopY);
            {
                std::lock_guard<std::mutex> pLock(g_tlasPrimaryChunksMutex);
                g_tlasPrimaryTerrainChunkKeys = s_primaryTerrainChunksScratch;
                g_primaryLodSections = primarySections;
                g_tlasPrimaryChunksVersion.fetch_add(1u, std::memory_order_release);
            }
            std::sort(
                s_cachedTerrainInstances.begin(),
                s_cachedTerrainInstances.end(),
                canonicalInstanceLess
            );
            instances.reserve(
                s_cachedTerrainInstances.size() + s_dynamicInstancesScratch.size()
            );
            instances.assign(
                s_cachedTerrainInstances.begin(),
                s_cachedTerrainInstances.end()
            );
            instances.insert(
                instances.end(),
                s_dynamicInstancesScratch.begin(),
                s_dynamicInstancesScratch.end()
            );
            activeWaterSectionCount = s_cachedTerrainWaterCount + dynWaterCount;
            activeMaxTopY = s_cachedTerrainMaxTopY;
            s_cachedTerrainInstBlasSerial = g_terrainBlasMutationSerial;
            s_cachedTerrainInstCullFp = terrainCullFingerprint;
            s_cachedTerrainInstancesValid = !s_orderedHadSlotFailure;
        }

        const auto diagNow = std::chrono::steady_clock::now();
        if(!diagLastPrintValid ||
           std::chrono::duration<float>(diagNow - diagLastPrint).count() > 5.0f)
        {
            if(diagLastPrintValid)
            {
                RTLog(std::string("[CULL DIAG]") +
                    " total=" + std::to_string(
                        diagBandCount[0] + diagBandCount[1] + diagBandCount[2] +
                        diagBandCount[3] + diagBandCount[4] + diagBandCount[5] +
                        diagBandCount[6]) +
                    " d<32=" + std::to_string(diagBandCount[0]) +
                    " 32-64=" + std::to_string(diagBandCount[1]) +
                    " 64-96=" + std::to_string(diagBandCount[2]) +
                    " 96-128=" + std::to_string(diagBandCount[3]) +
                    " 128-192=" + std::to_string(diagBandCount[4]) +
                    " 192-256=" + std::to_string(diagBandCount[5]) +
                    " >=256=" + std::to_string(diagBandCount[6]) +
                    " tris=" + std::to_string(diagTotalTriangles) +
                    " culled=" + std::to_string(diagCulledCount) +
                    " frustumCulled=" + std::to_string(diagFrustumCulled) +
                    " casterCulled=" + std::to_string(diagCasterCulled) +
                    " primaryMasked=" + std::to_string(s_cullPrimaryMaskedCount) +
                    " visKeys=" + std::to_string(
                        g_visibleSectionKeyCount.load()) +
                    " visCand=" + std::to_string(s_visCullCandidateCount) +
                    " visMode=" + std::to_string(visibleSectionCullMode()) +
                    " cullDist=" + std::to_string(diagCullLimit) +
                    " mode=" + std::to_string(tlasCullModeValue) +
                    " casterPlanes=" + std::to_string(s_casterPlaneCount) +
                    " keepBox=" + std::to_string(cullKeepBoxEnabled ? 1 : 0) +
                    " nearGuard=" + std::to_string(
                        static_cast<int>(cullNearGuardBlocks)) +
                    " planes=" + std::to_string(s_tlasFrustumPlanesValid ? 1 : 0) +
                    " base=" + std::to_string(s_tlasBasePlanesValid ? 1 : 0) +
                    " sun=" + std::to_string(s_sunShadowKeepValid ? 1 : 0));
            }
            diagLastPrint = diagNow;
            diagLastPrintValid = true;
            std::fill(std::begin(diagBandCount), std::end(diagBandCount), 0);
            std::fill(std::begin(diagBandTriangles), std::end(diagBandTriangles), 0);
            diagTotalTriangles = 0;
            diagCulledCount = 0;
            diagFrustumCulled = 0;
            diagCasterCulled = 0;
            s_cullPrimaryMaskedCount = 0;
            s_visCullCandidateCount = 0;
        }
        else
        {
            std::fill(std::begin(diagBandCount), std::end(diagBandCount), 0);
            std::fill(std::begin(diagBandTriangles), std::end(diagBandTriangles), 0);
            diagTotalTriangles = 0;
            diagCulledCount = 0;
            diagFrustumCulled = 0;
            diagCasterCulled = 0;
            s_cullPrimaryMaskedCount = 0;
            s_visCullCandidateCount = 0;
        }
    }

    if(instances.empty())
    {
        VkAccelerationStructureInstanceKHR inactive{};
        inactive.transform.matrix[0][0] = 1.0f;
        inactive.transform.matrix[1][1] = 1.0f;
        inactive.transform.matrix[2][2] = 1.0f;
        inactive.instanceCustomIndex = 0u;
        inactive.mask = 0u;
        inactive.instanceShaderBindingTableRecordOffset = 0u;
        inactive.flags =
            VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR |
            VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR;
        inactive.accelerationStructureReference = 0;
        instances.push_back(inactive);
        RTLogFlushed("[TLAS CULL] all instances culled; inactive placeholder in use");
    }

    g_tlasWaterSectionCount.store(activeWaterSectionCount, std::memory_order_relaxed);
    g_tlasWaterSectionCountValid.store(true, std::memory_order_relaxed);
    // 2026-12-26 (§154): Publish exact near-field TLAS terrain ceiling (+16m pad for
    // rooftop antennas/trees/entities) for fog_screen_apply god-ray exact skip & clamp.
    const float publishedTlasMaxTopY =
        (activeMaxTopY > -500.0f) ? (activeMaxTopY + 16.0f) : 320.0f;
    g_tlasMaxSectionTopY.store(publishedTlasMaxTopY, std::memory_order_relaxed);
    g_tlasMaxSectionTopYValid.store(true, std::memory_order_relaxed);

    rtxPreCmdAfterInstances = std::chrono::steady_clock::now();

    const VkAccelerationStructureKHR tlasHandleAtEntry = g_tlas;
    static std::vector<VkAccelerationStructureInstanceKHR> s_tlasInstancesShadow;

    bool tlasInstancesUnchanged =
        tlasHandleAtEntry != VK_NULL_HANDLE &&
        sectionsNeedingBuild.empty() &&
        s_tlasInstancesShadow.size() == instances.size() &&
        (instances.empty() ||
         std::memcmp(
             s_tlasInstancesShadow.data(),
             instances.data(),
             instances.size() * sizeof(VkAccelerationStructureInstanceKHR)
         ) == 0);
    bool tlasInstancesBufferRecreated = false;
    bool tlasStorageRecreated = false;


    auto destroyAS =
        getDestroyAccelerationStructure();

    auto createAS =
        getCreateAccelerationStructure();

    auto getBuildSizes =
        getGetAccelerationStructureBuildSizes();

    auto getASAddress =
        getGetAccelerationStructureDeviceAddress();

    auto cmdBuild =
        getCmdBuildAccelerationStructures();


    if(
        !destroyAS ||
        !createAS ||
        !getBuildSizes ||
        !getASAddress ||
        !cmdBuild
    )
    {
        throw std::runtime_error(
            "multi-Section TLAS Vulkan functions unavailable"
        );
    }

    // 2026-11-15：TLAS MODE_UPDATE 快路闸门。
    //   ORION_TLAS_UPDATE 默认 0 = 改动前行为：TLAS 恒 MODE_BUILD。
    //   1 = 下方保守护栏全部通过时走 MODE_UPDATE、沿用同一 g_tlas；任一护栏
    //       不满足一律回落 BUILD（首帧 / 重建后第一帧 / 容量扩容 / 实例数
    //       变化 / BLAS 引用逐项不一致）。
    // 回退：=0（或不设）即全部 BUILD，逐位旧行为；改完重启客户端生效。
    static const bool s_tlasUpdateEnabled = []()
    {
        const char* raw = std::getenv("ORION_TLAS_UPDATE");
        // Batch AL-1: default ON (rollback via ORION_TLAS_UPDATE=0).
        return raw == nullptr || raw[0] != '0';
    }();

    // 已带 ALLOW_UPDATE_BIT 构建的 TLAS 句柄；句柄不同（首建 / park / 重建 /
    // 销毁）一律不得 UPDATE —— 规范要求可更新形态必须在首次 BUILD 时带 flag。
    static VkAccelerationStructureKHR s_tlasAllowUpdateHandle =
        VK_NULL_HANDLE;



    constexpr VkDeviceSize TLAS_INSTANCE_STRIDE =
        sizeof(VkAccelerationStructureInstanceKHR);

    const size_t requiredInstanceCount =
        instances.size();

    const size_t previousCapacityInstances =
        static_cast<size_t>(
            g_tlasInstancesCapacity / TLAS_INSTANCE_STRIDE);

    size_t capacityInstances =
        previousCapacityInstances;

    if(requiredInstanceCount > previousCapacityInstances)
    {
        constexpr size_t TLAS_CAPACITY_SLACK_MIN = 4096u;

        size_t targetCapacity =
            requiredInstanceCount +
            requiredInstanceCount / 2u +
            TLAS_CAPACITY_SLACK_MIN;

        const size_t doublePreviousCapacity =
            previousCapacityInstances >
                std::numeric_limits<size_t>::max() / 2u
                ? std::numeric_limits<size_t>::max()
                : previousCapacityInstances * 2u;

        if(doublePreviousCapacity > targetCapacity)
        {
            targetCapacity = doublePreviousCapacity;
        }

        capacityInstances =
            (targetCapacity +
             63u) &
            ~static_cast<size_t>(63u);
    }

    const VkDeviceSize instanceBytes =
        static_cast<VkDeviceSize>(
            capacityInstances
        ) *
        TLAS_INSTANCE_STRIDE;


    if(
        g_tlasInstancesBuffer == VK_NULL_HANDLE ||
        g_tlasInstancesCapacity < instanceBytes
    )
    {
        if(g_tlasInstancesBuffer != VK_NULL_HANDLE)
        {
            parkTlasInstances();
        }

        tlasInstancesBufferRecreated = true;

        createBuffer(
            g_device,
            g_physicalDevice,
            instanceBytes,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            g_tlasInstancesBuffer,
            g_tlasInstancesMemory
        );

        g_tlasInstancesCapacity =
            instanceBytes;

        check(
            vkMapMemory(
                g_device,
                g_tlasInstancesMemory,
                0,
                VK_WHOLE_SIZE,
                0,
                &g_tlasInstancesMapped
            ),
            "persistently map multi-Section TLAS instance buffer failed"
        );

        g_tlasInstancesAddress =
            getBufferDeviceAddress(
                g_device,
                g_tlasInstancesBuffer
            );
    }




    VkAccelerationStructureGeometryInstancesDataKHR
        instanceData{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR
        };

    instanceData.arrayOfPointers =
        VK_FALSE;

    instanceData.data.deviceAddress =
        g_tlasInstancesAddress;


    VkAccelerationStructureGeometryKHR
        tlasGeometry{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR
        };

    tlasGeometry.geometryType =
        VK_GEOMETRY_TYPE_INSTANCES_KHR;

    tlasGeometry.geometry.instances =
        instanceData;


    VkAccelerationStructureBuildGeometryInfoKHR
        tlasBuildInfo{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR
        };

    tlasBuildInfo.type =
        VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;

    // 仅闸门开时注入 ALLOW_UPDATE_BIT：这是一次性结构改动，影响该 TLAS 后续
    // 能否走 UPDATE；闸门关时 flags 与改动前逐位一致。带 flag 的首次 BUILD
    // 时间可能略增（驱动需预留可更新形态空间），属预期代价。
    tlasBuildInfo.flags =
        VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR |
        (s_tlasUpdateEnabled
            ? VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR
            : 0);

    tlasBuildInfo.mode =
        VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;

    tlasBuildInfo.geometryCount = 1;
    tlasBuildInfo.pGeometries =
        &tlasGeometry;


    const uint32_t tlasPrimitiveCount =
        static_cast<uint32_t>(
            instances.size()
        );


    const uint32_t tlasCapacityPrimitiveCount =
        static_cast<uint32_t>(
            capacityInstances
        );


    VkAccelerationStructureBuildSizesInfoKHR
        tlasSizes{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR
        };


    getBuildSizes(
        g_device,
        VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
        &tlasBuildInfo,
        &tlasCapacityPrimitiveCount,
        &tlasSizes
    );


    if(
        g_tlas == VK_NULL_HANDLE ||
        g_tlasBuffer == VK_NULL_HANDLE ||
        g_tlasAsSize < tlasSizes.accelerationStructureSize
    )
    {
        if(
            g_tlas != VK_NULL_HANDLE ||
            g_tlasBuffer != VK_NULL_HANDLE
        )
        {
            parkTlasStorage();
        }

        createBuffer(
            g_device,
            g_physicalDevice,
            tlasSizes.accelerationStructureSize,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            g_tlasBuffer,
            g_tlasMemory
        );


    VkAccelerationStructureCreateInfoKHR
        tlasCreateInfo{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR
        };

    tlasCreateInfo.buffer =
        g_tlasBuffer;

    tlasCreateInfo.size =
        tlasSizes.accelerationStructureSize;

    tlasCreateInfo.type =
        VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;


        check(
            createAS(
                g_device,
                &tlasCreateInfo,
                nullptr,
                &g_tlas
            ),
            "create multi-Section TLAS failed"
        );

        g_tlasAsSize =
            tlasSizes.accelerationStructureSize;

        tlasStorageRecreated = true;

        // 新对象即将按上面的 flags 构建：仅闸门开时它才是可更新形态；
        // 闸门关时句柄置空，后续帧一律回落 BUILD。
        s_tlasAllowUpdateHandle =
            s_tlasUpdateEnabled ? g_tlas : VK_NULL_HANDLE;
    }


    if(
        tlasSizes.buildScratchSize > 0 &&
        (
            g_tlasScratchBuffer == VK_NULL_HANDLE ||
            g_tlasScratchCapacity < tlasSizes.buildScratchSize
        )
    )
    {
        if(g_tlasScratchBuffer != VK_NULL_HANDLE)
        {
            parkTlasScratch();
        }

        g_tlasScratchCapacity =
            tlasSizes.buildScratchSize;

        createBuffer(
            g_device,
            g_physicalDevice,
            g_tlasScratchCapacity,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            g_tlasScratchBuffer,
            g_tlasScratchMemory
        );


        g_tlasScratchAddress =
            getBufferDeviceAddress(
                g_device,
                g_tlasScratchBuffer
            );
    }


    // UPDATE 保守护栏：以下全部通过才允许 MODE_UPDATE，任一不满足回落 BUILD。
    // 比较仅在闸门开时执行；关闸门零额外遍历。
    bool tlasCanUpdate = false;
    std::string tlasUpdateRejectReason = "gate off";
    if(s_tlasUpdateEnabled)
    {
        if(tlasHandleAtEntry == VK_NULL_HANDLE)
        {
            tlasUpdateRejectReason = "first create";
        }
        else if(tlasStorageRecreated || tlasInstancesBufferRecreated)
        {
            tlasUpdateRejectReason = "storage/instance buffer recreated";
        }
        else if(s_tlasAllowUpdateHandle != g_tlas)
        {
            tlasUpdateRejectReason = "existing TLAS lacks ALLOW_UPDATE";
        }
        else if(s_tlasInstancesShadow.size() != instances.size())
        {
            // 规范：UPDATE 实例数必须与 src TLAS 构建时一致，不允许增删实例。
            tlasUpdateRejectReason = "instance count changed";
        }
        else
        {
            // 保守项：规范对 UPDATE 下更换 BLAS 引用存在不确定性，逐项比对
            // accelerationStructureReference，任一变化一律回落 BUILD，不赌。
            auto isSameDynamicRingAddress = [&](uint64_t a, uint64_t b) -> bool
            {
                if(a == 0ull || b == 0ull)
                {
                    return false;
                }
                for(const RTSectionAS* dynSec : s_dynamicSectionsScratch)
                {
                    if(dynSec == nullptr || !dynSec->hasDynamicRing)
                    {
                        continue;
                    }
                    bool foundA = false;
                    bool foundB = false;
                    for(uint32_t s = 0u; s < DYNAMIC_BLAS_RING_SLOTS; ++s)
                    {
                        const uint64_t addr =
                            static_cast<uint64_t>(dynSec->dynamicRing[s].blasAddress);
                        if(addr == a) foundA = true;
                        if(addr == b) foundB = true;
                    }
                    if(foundA && foundB)
                    {
                        return true;
                    }
                }
                return false;
            };

            bool referencesStable = true;

            for(size_t i = 0u; i < instances.size(); ++i)
            {
                const uint64_t prevRef =
                    static_cast<uint64_t>(s_tlasInstancesShadow[i].accelerationStructureReference);
                const uint64_t curRef =
                    static_cast<uint64_t>(instances[i].accelerationStructureReference);
                if(prevRef != curRef && !isSameDynamicRingAddress(prevRef, curRef))
                {
                    referencesStable = false;
                    break;
                }
            }

            if(!referencesStable)
            {
                tlasUpdateRejectReason = "blas reference changed";
            }
            else
            {
                tlasCanUpdate = true;
            }
        }
    }


    struct BlasBuildWave
    {
        size_t begin = 0u;
        size_t end = 0u;
        VkDeviceSize scratchBytes = 0u;
    };

    static std::vector<RTSectionAS*> liveSectionsToBuild;
    liveSectionsToBuild.clear();
    static std::vector<VkDeviceSize> waveScratchOffsets;
    waveScratchOffsets.clear();
    static std::vector<BlasBuildWave> blasBuildWaves;
    blasBuildWaves.clear();

    VkDeviceSize requiredBlasScratchSize = maxBLASScratchSize;

    if(!sectionsNeedingBuild.empty())
    {
        liveSectionsToBuild.reserve(sectionsNeedingBuild.size());
        for(RTSectionAS* section : sectionsNeedingBuild)
        {
            if(section == nullptr)
            {
                continue;
            }

            const auto liveEntry = g_sectionBLAS.find(section->sectionKey);
            if(liveEntry == g_sectionBLAS.end() ||
               &liveEntry->second != section)
            {
                static uint64_t blasStaleSkips = 0u;
                ++blasStaleSkips;
                if(blasStaleSkips <= 5u || (blasStaleSkips % 100u) == 0u)
                {
                    std::stringstream staleLog;
                    staleLog
                        << "[SECTION BLAS GUARD] skip#" << blasStaleSkips
                        << " key=" << section->sectionKey
                        << " (entry erased while queued)";
                    RTLog(staleLog.str());
                }
                continue;
            }

            liveSectionsToBuild.push_back(section);
        }

        if(!liveSectionsToBuild.empty())
        {
            static const VkDeviceSize s_blasScratchAlign = []() -> VkDeviceSize
            {
                if(g_physicalDevice == VK_NULL_HANDLE)
                {
                    return 256u;
                }
                VkPhysicalDeviceAccelerationStructurePropertiesKHR asProps{
                    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR
                };
                VkPhysicalDeviceProperties2 props2{
                    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2
                };
                props2.pNext = &asProps;
                vkGetPhysicalDeviceProperties2(g_physicalDevice, &props2);
                const VkDeviceSize minAlign = static_cast<VkDeviceSize>(
                    asProps.minAccelerationStructureScratchOffsetAlignment
                );
                return minAlign > 256u ? minAlign : 256u;
            }();

            constexpr VkDeviceSize kMaxBlasWaveScratchBytes = 16ull * 1024ull * 1024ull;
            waveScratchOffsets.resize(liveSectionsToBuild.size());

            size_t waveBegin = 0u;
            VkDeviceSize waveOffset = 0u;
            for(size_t i = 0u; i < liveSectionsToBuild.size(); ++i)
            {
                const RTSectionAS* sec = liveSectionsToBuild[i];
                const bool willUpdate =
                    sec->pendingRefit &&
                    (!sec->hasDynamicRing ||
                     sec->dynamicRing[sec->refitSrcDynamicSlot].everBuilt);
                VkDeviceSize req = willUpdate ? sec->updateScratchSize : sec->buildScratchSize;
                if(req == 0u)
                {
                    req = std::max(sec->buildScratchSize, sec->updateScratchSize);
                }
                const VkDeviceSize alignedReq =
                    (req + s_blasScratchAlign - 1u) & ~(s_blasScratchAlign - 1u);

                if(i > waveBegin && waveOffset + alignedReq > kMaxBlasWaveScratchBytes)
                {
                    blasBuildWaves.push_back(BlasBuildWave{waveBegin, i, waveOffset});
                    requiredBlasScratchSize = std::max(requiredBlasScratchSize, waveOffset);
                    waveBegin = i;
                    waveOffset = 0u;
                }

                waveScratchOffsets[i] = waveOffset;
                waveOffset += alignedReq;
            }

            if(waveBegin < liveSectionsToBuild.size())
            {
                blasBuildWaves.push_back(BlasBuildWave{
                    waveBegin,
                    liveSectionsToBuild.size(),
                    waveOffset
                });
                requiredBlasScratchSize = std::max(requiredBlasScratchSize, waveOffset);
            }
        }
    }


    if(!s_regionBuildsThisFrame.empty())
    {
        const VkDeviceSize align = regionBlasScratchAlign();
        constexpr VkDeviceSize kMaxRegionWaveScratchBytes = 16ull * 1024ull * 1024ull;
        VkDeviceSize waveScratch = 0u;
        size_t waveCount = 0u;
        for(uint64_t rKey : s_regionBuildsThisFrame)
        {
            auto it = s_regionBlasMap.find(rKey);
            if(it == s_regionBlasMap.end())
            {
                continue;
            }
            const VkDeviceSize req = std::max<VkDeviceSize>(it->second.buildScratchSize, 256u);
            const VkDeviceSize alignedReq = (req + align - 1u) & ~(align - 1u);
            if(waveCount > 0u && waveScratch + alignedReq > kMaxRegionWaveScratchBytes)
            {
                requiredBlasScratchSize = std::max(requiredBlasScratchSize, waveScratch);
                waveScratch = 0u;
                waveCount = 0u;
            }
            waveScratch += alignedReq;
            ++waveCount;
        }
        if(waveCount > 0u)
        {
            requiredBlasScratchSize = std::max(requiredBlasScratchSize, waveScratch);
        }
    }

    VkBuffer blasScratchBuffer =
        VK_NULL_HANDLE;

    VkDeviceMemory blasScratchMemory =
        VK_NULL_HANDLE;

    VkDeviceAddress blasScratchAddress =
        0;


    if(
        (!liveSectionsToBuild.empty() || !s_regionBuildsThisFrame.empty()) &&
        requiredBlasScratchSize > 0
    )
    {
        RtxSectionBuildBufferSlot blasScratchSlot;

        if(g_blasScratchPool.tryAcquire(requiredBlasScratchSize, blasScratchSlot))
        {
            blasScratchBuffer = blasScratchSlot.buffer;
            blasScratchMemory = blasScratchSlot.memory;

            g_sectionBuildPoolReuseCount += 1u;
        }
        else
        {

            const VkDeviceSize blasScratchSlotBytes =
                sectionBuildPoolSlotBytes(requiredBlasScratchSize);

            createBuffer(
                g_device,
                g_physicalDevice,
                blasScratchSlotBytes,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                    VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                blasScratchBuffer,
                blasScratchMemory
            );

            g_blasScratchPool.adopt(
                blasScratchBuffer,
                blasScratchMemory,
                blasScratchSlotBytes
            );

            g_sectionBuildPoolAllocCount += 1u;
        }


        blasScratchAddress =
            getBufferDeviceAddress(
                g_device,
                blasScratchBuffer
            );
    }


    rtxPreCmdAfterTlas = std::chrono::steady_clock::now();

    VkCommandBufferAllocateInfo allocateInfo{
        VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO
    };

    allocateInfo.commandPool =
        g_rtCommandPool;

    allocateInfo.level =
        VK_COMMAND_BUFFER_LEVEL_PRIMARY;

    allocateInfo.commandBufferCount =
        1;


    VkCommandBuffer cmd =
        VK_NULL_HANDLE;

    rtxTailBeforeCommandRecord = std::chrono::steady_clock::now();

    check(
        vkAllocateCommandBuffers(
            g_device,
            &allocateInfo,
            &cmd
        ),
        "allocate Section AS command buffer failed"
    );

    if(tlasStorageRecreated || tlasInstancesBufferRecreated)
    {
        tlasInstancesUnchanged = false;
    }


    VkCommandBufferBeginInfo beginInfo{
        VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO
    };

    beginInfo.flags =
        VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;


    check(
        vkBeginCommandBuffer(
            cmd,
            &beginInfo
        ),
        "begin Section AS command buffer failed"
    );

    const uint32_t geomTsSlot = beginGeomGpuTimestamp(cmd);


    bool anyPendingRefit = false;
    for(const RTSectionAS* section : sectionsNeedingBuild)
    {
        if(section != nullptr &&
           !section->hasDynamicRing &&
           (section->pendingRefit || section->pendingInPlaceRebuild))
        {
            anyPendingRefit = true;
            break;
        }
    }
    if(anyPendingRefit)
    {
        VkMemoryBarrier refitWarBarrier{
            VK_STRUCTURE_TYPE_MEMORY_BARRIER
        };
        refitWarBarrier.srcAccessMask =
            VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR |
            VK_ACCESS_SHADER_READ_BIT;
        refitWarBarrier.dstAccessMask =
            VK_ACCESS_TRANSFER_WRITE_BIT |
            VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        vkCmdPipelineBarrier(
            cmd,
            VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
            VK_PIPELINE_STAGE_TRANSFER_BIT |
                VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            0,
            1,
            &refitWarBarrier,
            0,
            nullptr,
            0,
            nullptr
        );
    }

    if(!pendingUploads.empty())
    {
        for(const PendingSectionUpload& upload : pendingUploads)
        {
            const auto liveEntry =
                (upload.section != nullptr)
                    ? g_sectionBLAS.find(upload.section->sectionKey)
                    : g_sectionBLAS.end();

            const bool staleEntry =
                upload.section == nullptr ||
                liveEntry == g_sectionBLAS.end() ||
                &liveEntry->second != upload.section;

            if(
                vertexStagingBuffer == VK_NULL_HANDLE ||
                upload.section == nullptr ||
                upload.section->vertexBuffer == VK_NULL_HANDLE ||
                upload.section->vertexBytes == 0u ||
                staleEntry
            )
            {
                static uint64_t guardSkips = 0u;

                ++guardSkips;

                if(
                    guardSkips <= 5u ||
                    (guardSkips % 100u) == 0u
                )
                {
                    std::stringstream guardLog;
                    guardLog
                        << "[SECTION UPLOAD GUARD] skip#" << guardSkips
                        << " stagingNull="
                        << (vertexStagingBuffer == VK_NULL_HANDLE ? 1 : 0)
                        << " sectionNull=" << (upload.section == nullptr ? 1 : 0)
                        << " vbNull="
                        << ((upload.section == nullptr ||
                             upload.section->vertexBuffer == VK_NULL_HANDLE) ? 1 : 0)
                        << " key="
                        << (upload.section != nullptr ? upload.section->sectionKey : 0ull)
                        << " vertexBytes="
                        << (upload.section != nullptr
                                ? static_cast<unsigned long long>(
                                      upload.section->vertexBytes)
                                : 0ull)
                        << " stale=" << (staleEntry ? 1 : 0)
                        << " stagingOffset="
                        << static_cast<unsigned long long>(upload.stagingOffset);

                    RTLog(guardLog.str());
                }

                continue;
            }

            if(upload.activeTrimUpload)
            {
                VkBufferCopy copies[2]{};
                uint32_t copyCount = 0u;
                if(upload.stagingVertexBytes > 0u)
                {
                    copies[copyCount].srcOffset = upload.stagingOffset;
                    copies[copyCount].dstOffset = 0u;
                    copies[copyCount].size = upload.stagingVertexBytes;
                    ++copyCount;
                }
                if(upload.stagingMotionBytes > 0u)
                {
                    copies[copyCount].srcOffset = upload.stagingMotionOffset;
                    copies[copyCount].dstOffset = upload.section->vertexMotionOffset;
                    copies[copyCount].size = upload.stagingMotionBytes;
                    ++copyCount;
                }
                if(copyCount > 0u)
                {
                    vkCmdCopyBuffer(
                        cmd,
                        vertexStagingBuffer,
                        upload.section->vertexBuffer,
                        copyCount,
                        copies
                    );
                }
            }
            else
            {
                VkBufferCopy copy{};

                copy.srcOffset =
                    upload.stagingOffset;

                copy.dstOffset = 0;

                copy.size =
                    upload.section->vertexBytes;


                vkCmdCopyBuffer(
                    cmd,
                    vertexStagingBuffer,
                    upload.section->vertexBuffer,
                    1,
                    &copy
                );
            }
        }


        VkMemoryBarrier uploadBarrier{
            VK_STRUCTURE_TYPE_MEMORY_BARRIER
        };

        uploadBarrier.srcAccessMask =
            VK_ACCESS_TRANSFER_WRITE_BIT;

        uploadBarrier.dstAccessMask =
            VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR |
            VK_ACCESS_SHADER_READ_BIT;


        vkCmdPipelineBarrier(
            cmd,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR |
                VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
            0,
            1,
            &uploadBarrier,
            0,
            nullptr,
            0,
            nullptr
        );
    }


    if(!liveSectionsToBuild.empty())
    {
        recordSectionOmmBuildBatch(cmd, liveSectionsToBuild);
    }

    markGeomGpuTimestamp(cmd, geomTsSlot, 1u);


    VkMemoryBarrier asBuildBarrier{
        VK_STRUCTURE_TYPE_MEMORY_BARRIER
    };

    asBuildBarrier.srcAccessMask =
        VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;

    asBuildBarrier.dstAccessMask =
        VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR |
        VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;


    GeomBlasDiagMeta blasDiagMeta{};
    blasDiagMeta.sectionCount = static_cast<uint32_t>(liveSectionsToBuild.size());
    for(const RTSectionAS* sec : liveSectionsToBuild)
    {
        if(sec == nullptr) continue;
        const bool useActiveTrim =
            kDYN_BLAS_ACTIVE_UPLOAD_OPT &&
            isDynamicBlasClass(sec->sectionKey) &&
            !sec->indexedGeometry &&
            sec->capacityTriangleCount > 0u &&
            sec->activeTriangleCount > 0u;
        const uint32_t builtTris =
            useActiveTrim
                ? std::min(sec->activeTriangleCount, sec->triangleCount)
                : sec->triangleCount;
        const bool isUpd =
            sec->pendingRefit &&
            (!sec->hasDynamicRing
                 ? (!useActiveTrim || sec->lastBuiltPrimitiveCount == builtTris)
                 : (sec->dynamicRing[sec->refitSrcDynamicSlot % DYNAMIC_BLAS_RING_SLOTS].everBuilt &&
                    (!useActiveTrim ||
                     sec->dynamicRing[sec->refitSrcDynamicSlot % DYNAMIC_BLAS_RING_SLOTS].builtPrimitiveCount ==
                         builtTris)));
        if(isUpd)
        {
            ++blasDiagMeta.updateCount;
        }
        else
        {
            ++blasDiagMeta.buildCount;
        }
        blasDiagMeta.totalTris += builtTris;
        if(builtTris >= blasDiagMeta.topTris)
        {
            blasDiagMeta.topKey = sec->sectionKey;
            blasDiagMeta.topTris = builtTris;
            blasDiagMeta.topActiveTris = sec->activeTriangleCount;
            blasDiagMeta.topIsUpdate = isUpd;
            blasDiagMeta.topDynamicRing = sec->hasDynamicRing;
        }
    }

    const auto rtxRecBlasStart = std::chrono::steady_clock::now();
    for(const BlasBuildWave& wave : blasBuildWaves)
    {
        const size_t waveCount = wave.end - wave.begin;
        std::span<RTSectionAS* const> waveSections(
            liveSectionsToBuild.data() + wave.begin,
            waveCount
        );
        std::span<const VkDeviceSize> waveOffsets(
            waveScratchOffsets.data() + wave.begin,
            waveCount
        );

        recordSectionBLASBuildWave(
            cmd,
            waveSections,
            waveOffsets,
            blasScratchAddress
        );

        vkCmdPipelineBarrier(
            cmd,
            VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            0,
            1,
            &asBuildBarrier,
            0,
            nullptr,
            0,
            nullptr
        );

        for(RTSectionAS* section : waveSections)
        {
            enqueueBlasCompactionQuery(
                cmd,
                *section
            );
        }
    }
    if(!s_regionBuildsThisFrame.empty())
    {
        recordRegionBlasBuildWaves(
            cmd,
            s_regionBuildsThisFrame,
            blasScratchAddress,
            asBuildBarrier);
    }
    const auto rtxRecAfterBlas = std::chrono::steady_clock::now();

    const uint64_t terrainBlasSerialBeforeCompact = g_terrainBlasMutationSerial;
    std::vector<BlasCompactedAddressRemap> blasCompactedRemaps;
    const bool compactedAnySectionBlas = recordPendingBlasCompactions(
        cmd,
        blasCompactedRemaps,
        rebuiltSectionCount > 1u
    );
    const bool compactedAnyRegionBlas =
        recordPendingRegionBlasCompactions(cmd, blasCompactedRemaps);
    const bool compactedAnyBlas = compactedAnySectionBlas || compactedAnyRegionBlas;
    if(g_terrainBlasMutationSerial > terrainBlasSerialBeforeCompact)
    {
        s_trackedOrderedBlasSerial +=
            (g_terrainBlasMutationSerial - terrainBlasSerialBeforeCompact);
    }
    if(compactedAnyBlas && !blasCompactedRemaps.empty())
    {
        for(VkAccelerationStructureInstanceKHR& inst : instances)
        {
            for(const BlasCompactedAddressRemap& remap : blasCompactedRemaps)
            {
                if(inst.accelerationStructureReference == remap.oldAddress)
                {
                    inst.accelerationStructureReference = remap.newAddress;
                    break;
                }
            }
        }
        std::sort(
            instances.begin(),
            instances.end(),
            [](const VkAccelerationStructureInstanceKHR& a,
               const VkAccelerationStructureInstanceKHR& b)
            {
                if(a.accelerationStructureReference != b.accelerationStructureReference)
                {
                    return a.accelerationStructureReference < b.accelerationStructureReference;
                }
                if(a.instanceCustomIndex != b.instanceCustomIndex)
                {
                    return a.instanceCustomIndex < b.instanceCustomIndex;
                }
                if(a.mask != b.mask)
                {
                    return a.mask < b.mask;
                }
                return a.instanceShaderBindingTableRecordOffset <
                       b.instanceShaderBindingTableRecordOffset;
            }
        );
        tlasInstancesUnchanged = false;
        tlasCanUpdate = false;
        tlasUpdateRejectReason = "blas compacted";
        s_cachedTerrainInstancesValid = false;
    }
    const auto rtxRecAfterCompact = std::chrono::steady_clock::now();


    markGeomGpuTimestamp(cmd, geomTsSlot, 2u);

    tlasBuildInfo.dstAccelerationStructure =
        g_tlas;

    const bool updateTlas = tlasCanUpdate;

    tlasBuildInfo.mode =
        updateTlas
            ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR
            : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;

    tlasBuildInfo.srcAccelerationStructure =
        updateTlas
            ? g_tlas
            : VK_NULL_HANDLE;

    tlasBuildInfo.scratchData.deviceAddress =
        g_tlasScratchAddress;


    VkAccelerationStructureBuildRangeInfoKHR
        tlasRange{};

    tlasRange.primitiveCount =
        tlasPrimitiveCount;


    const VkAccelerationStructureBuildRangeInfoKHR*
        tlasRanges[] =
        {
            &tlasRange
        };


    RTXMarkPhase("tlas:build");

    g_rtxDetailInstances.store(
        static_cast<uint64_t>(instances.size()),
        std::memory_order_relaxed
    );

    if(!tlasInstancesUnchanged)
    {
        // 闸门开时每 5 秒打一条 UPDATE/BUILD 选路与回落原因；关闸门不进这段。
        if(s_tlasUpdateEnabled)
        {
            static std::chrono::steady_clock::time_point s_tlasUpdateLastPrint{};
            static bool s_tlasUpdateLastValid = false;
            const auto tlasUpdateNow = std::chrono::steady_clock::now();

            if(!s_tlasUpdateLastValid ||
               std::chrono::duration<float>(
                   tlasUpdateNow - s_tlasUpdateLastPrint).count() > 5.0f)
            {
                s_tlasUpdateLastValid = true;
                s_tlasUpdateLastPrint = tlasUpdateNow;

                RTLog(std::string("[TLAS UPDATE] mode=") +
                    (updateTlas ? "UPDATE" : "BUILD") +
                    " reason=" + tlasUpdateRejectReason +
                    " instances=" + std::to_string(instances.size()));
            }
        }

        VkMemoryBarrier tlasWarBarrier{
            VK_STRUCTURE_TYPE_MEMORY_BARRIER
        };
        tlasWarBarrier.srcAccessMask =
            VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        tlasWarBarrier.dstAccessMask =
            VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        vkCmdPipelineBarrier(
            cmd,
            VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
            VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            0u,
            1u,
            &tlasWarBarrier,
            0u,
            nullptr,
            0u,
            nullptr
        );

        cmdBuild(
            cmd,
            1,
            &tlasBuildInfo,
            tlasRanges
        );
    }

    // Publish this batch's AS writes to later rendering submissions on g_queue.
    // Queue submission order alone is not a memory dependency.  Keep this
    // outside the TLAS-build branch: unchanged instances can still reference
    // BLASes updated in place above.  Compute ray queries also read these ASes.
    VkMemoryBarrier asPublishBarrier{
        VK_STRUCTURE_TYPE_MEMORY_BARRIER
    };
    asPublishBarrier.srcAccessMask =
        VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    asPublishBarrier.dstAccessMask =
        VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
    vkCmdPipelineBarrier(
        cmd,
        VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
        VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        0u,
        1u,
        &asPublishBarrier,
        0u,
        nullptr,
        0u,
        nullptr
    );

    RTXMarkPhase("tlas:built");
    const auto rtxRecAfterTlas = std::chrono::steady_clock::now();

    markGeomGpuTimestamp(cmd, geomTsSlot, 3u);


    check(
        vkEndCommandBuffer(cmd),
        "end Section AS command buffer failed"
    );

    rtxTailAfterCommandRecord = std::chrono::steady_clock::now();


    VkSubmitInfo submitInfo{
        VK_STRUCTURE_TYPE_SUBMIT_INFO
    };

    submitInfo.commandBufferCount =
        1;

    submitInfo.pCommandBuffers =
        &cmd;


    const bool rebuildPublishesTlasDescriptor =
        g_tlasDescriptorHandle != g_tlas;

    const auto perfL10QueueIdleStart =
        std::chrono::steady_clock::now();

    if(rebuildPublishesTlasDescriptor)
    {
        PERF_L10_TIME_STALL("worldGeometryQueueIdle", check(
            vkQueueWaitIdle(g_queue),
            "wait RT queue before Section AS rebuild failed"
        ));

    }

    perfL10QueueIdleMilliseconds =
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() -
            perfL10QueueIdleStart
        ).count();


    if(
        g_sectionRetirementFencesReady &&
        g_sectionRetirementRing[previousRetirementSlot].fencePending
    )
    {
        VkFence previousBuildFence =
            g_sectionRetirementFences[previousRetirementSlot];

        VkResult previousBuildStatus =
            VK_NOT_READY;

        PERF_L10_TIME_STALL(
            "sectionBuildFenceWait",
            previousBuildStatus = vkGetFenceStatus(
                g_device,
                previousBuildFence
            )
        );

        if(previousBuildStatus == VK_NOT_READY)
        {
            static bool s_tailFenceWaitFallbackLogged = false;

            if(!s_tailFenceWaitFallbackLogged)
            {
                s_tailFenceWaitFallbackLogged = true;

                RTLog(
                    "[SECTION BUILD FENCE] tail poll found the previous batch "
                    "still in flight (entry gate bypassed?)"
                );
            }

            previousBuildStatus = vkWaitForFences(
                g_device,
                1,
                &previousBuildFence,
                VK_TRUE,
                static_cast<uint64_t>(
                    SECTION_REBUILD_FENCE_WAIT_MS > 0u
                        ? SECTION_REBUILD_FENCE_WAIT_MS
                        : 2u
                ) * 1000000ull
            );

            if(previousBuildStatus == VK_TIMEOUT)
            {
                previousBuildStatus = vkWaitForFences(
                    g_device,
                    1,
                    &previousBuildFence,
                    VK_TRUE,
                    std::numeric_limits<uint64_t>::max()
                );
            }
        }

        check(
            previousBuildStatus,
            "wait previous Section build fence failed"
        );

        reapSignaledRetirements();
    }

    rtxTailAfterFenceWait = std::chrono::steady_clock::now();

    if(!tlasInstancesUnchanged)
    {
        const size_t copyBytes = static_cast<size_t>(tlasPrimitiveCount) * TLAS_INSTANCE_STRIDE;
        if(g_tlasInstancesMapped != nullptr)
        {
            std::memcpy(
                g_tlasInstancesMapped,
                instances.data(),
                copyBytes
            );
        }
        else
        {
            void* mappedInstances = nullptr;

            check(
                vkMapMemory(
                    g_device,
                    g_tlasInstancesMemory,
                    0,
                    instanceBytes,
                    0,
                    &mappedInstances
                ),
                "map multi-Section TLAS instance buffer failed"
            );

            std::memcpy(
                mappedInstances,
                instances.data(),
                copyBytes
            );

            vkUnmapMemory(
                g_device,
                g_tlasInstancesMemory
            );
        }
    }


    VkFence buildFence =
        VK_NULL_HANDLE;

    if(g_sectionRetirementFencesReady)
    {
        buildFence =
            g_sectionRetirementFences[g_currentRetirementSlot];

        check(
            vkResetFences(
                g_device,
                1,
                &buildFence
            ),
            "reset Section retirement fence failed"
        );
    }

    check(
        vkQueueSubmit(
            g_queue,
            1,
            &submitInfo,
            buildFence
        ),
        "submit Section BLAS/TLAS build failed"
    );

    commitGeomGpuTimestamp(geomTsSlot, g_perfL10FrameSerial, blasDiagMeta);

    rtxTailAfterSubmit = std::chrono::steady_clock::now();

    if(!tlasInstancesUnchanged)
    {
        if(std::getenv("ORION_TLAS_DELTA") != nullptr)
        {
            const size_t prevSize = s_tlasInstancesShadow.size();
            const size_t nowSize = instances.size();
            const size_t shorter = prevSize < nowSize ? prevSize : nowSize;
            size_t posDiff = 0u;

            for(size_t i = 0u; i < shorter; ++i)
            {
                if(s_tlasInstancesShadow[i].accelerationStructureReference !=
                   instances[i].accelerationStructureReference)
                {
                    ++posDiff;
                }
            }

            uint64_t hashPrev = 1469598103934665603ull;
            uint64_t hashNow = 1469598103934665603ull;

            for(size_t i = 0u; i < prevSize; ++i)
            {
                hashPrev =
                    (hashPrev ^ s_tlasInstancesShadow[i].accelerationStructureReference) *
                    1099511628211ull;
            }

            for(size_t i = 0u; i < nowSize; ++i)
            {
                hashNow =
                    (hashNow ^ instances[i].accelerationStructureReference) *
                    1099511628211ull;
            }

            std::fprintf(
                stderr,
                "[TLAS DELTA] prev=%zu now=%zu posDiff=%zu hashPrev=%016llx hashNow=%016llx\n",
                prevSize,
                nowSize,
                posDiff,
                static_cast<unsigned long long>(hashPrev),
                static_cast<unsigned long long>(hashNow)
            );

            std::fflush(stderr);
        }

        s_tlasInstancesShadow = instances;
    }

    {
        static std::chrono::steady_clock::time_point s_tlasSkipLastPrint{};
        static bool s_tlasSkipLastValid = false;

        const auto skipNow = std::chrono::steady_clock::now();
        if(!s_tlasSkipLastValid ||
           std::chrono::duration<float>(skipNow - s_tlasSkipLastPrint).count() > 5.0f)
        {
            RTLog(std::string("[TLAS SKIP]") +
                (tlasInstancesUnchanged ? " skipped=true" : " skipped=false") +
                " instances=" + std::to_string(instances.size()));
            s_tlasSkipLastPrint = skipNow;
            s_tlasSkipLastValid = true;
        }
    }

    if(g_sectionRetirementFencesReady)
    {
        g_sectionRetirement->fencePending =
            true;
    }


    g_tlasInstanceCount =
        instances.size();

    for(RTSectionAS* section : sectionsNeedingBuild)
    {
        deferSectionOpacityMicromapBuildInputs(*section);
    }


    g_deferredSectionBuild.commandBuffer =
        cmd;

    g_deferredSectionBuild.blasScratchBuffer =
        blasScratchBuffer;

    g_deferredSectionBuild.blasScratchMemory =
        blasScratchMemory;

    g_deferredSectionBuild.blasScratchSize =
        requiredBlasScratchSize;

    g_deferredSectionBuild.vertexStagingBuffer =
        vertexStagingBuffer;

    g_deferredSectionBuild.vertexStagingMemory =
        vertexStagingMemory;

    g_deferredSectionBuild.vertexStagingSize =
        totalStagingBytes;

    cmd = VK_NULL_HANDLE;
    blasScratchBuffer = VK_NULL_HANDLE;
    blasScratchMemory = VK_NULL_HANDLE;
    vertexStagingBuffer = VK_NULL_HANDLE;
    vertexStagingMemory = VK_NULL_HANDLE;


    VkAccelerationStructureDeviceAddressInfoKHR
        tlasAddressInfo{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR
        };

    tlasAddressInfo.accelerationStructure =
        g_tlas;


    g_tlasDeviceAddress =
        getASAddress(
            g_device,
            &tlasAddressInfo
        );




    VkWriteDescriptorSetAccelerationStructureKHR
        tlasDescriptorInfo{
            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR
        };

    tlasDescriptorInfo.accelerationStructureCount =
        1;

    tlasDescriptorInfo.pAccelerationStructures =
        &g_tlas;


    VkWriteDescriptorSet tlasWrite{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET
    };

    tlasWrite.pNext =
        &tlasDescriptorInfo;

    tlasWrite.dstSet =
        g_rayTracingDescriptorSet;

    tlasWrite.dstBinding = 0;
    tlasWrite.descriptorCount = 1;

    tlasWrite.descriptorType =
        VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;


    if(g_tlasDescriptorHandle != g_tlas)
    {
        vkUpdateDescriptorSets(
            g_device,
            1,
            &tlasWrite,
            0,
            nullptr
        );

        if(g_sunShadowSet != VK_NULL_HANDLE)
        {
            VkWriteDescriptorSet sunShadowTlasWrite{
                VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET
            };

            sunShadowTlasWrite.pNext =
                &tlasDescriptorInfo;

            sunShadowTlasWrite.dstSet =
                g_sunShadowSet;

            sunShadowTlasWrite.dstBinding = 1u;
            sunShadowTlasWrite.descriptorCount = 1u;

            sunShadowTlasWrite.descriptorType =
                VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;

            vkUpdateDescriptorSets(
                g_device,
                1,
                &sunShadowTlasWrite,
                0,
                nullptr
            );

            g_sunShadowTlasHandle =
                g_tlas;
        }

        if(g_terrainHeightSet != VK_NULL_HANDLE)
        {
            VkWriteDescriptorSet terrainHeightTlasWrite{
                VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET
            };

            terrainHeightTlasWrite.pNext =
                &tlasDescriptorInfo;

            terrainHeightTlasWrite.dstSet =
                g_terrainHeightSet;

            terrainHeightTlasWrite.dstBinding = 1u;
            terrainHeightTlasWrite.descriptorCount = 1u;

            terrainHeightTlasWrite.descriptorType =
                VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;

            vkUpdateDescriptorSets(
                g_device,
                1,
                &terrainHeightTlasWrite,
                0,
                nullptr
            );

            g_terrainHeightTlasHandle =
                g_tlas;
        }

        if(g_sunShadowFarSet != VK_NULL_HANDLE)
        {
            VkWriteDescriptorSet sunShadowFarTlasWrite{
                VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET
            };

            sunShadowFarTlasWrite.pNext =
                &tlasDescriptorInfo;

            sunShadowFarTlasWrite.dstSet =
                g_sunShadowFarSet;

            sunShadowFarTlasWrite.dstBinding = 1u;
            sunShadowFarTlasWrite.descriptorCount = 1u;

            sunShadowFarTlasWrite.descriptorType =
                VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;

            vkUpdateDescriptorSets(
                g_device,
                1,
                &sunShadowFarTlasWrite,
                0,
                nullptr
            );

            g_sunShadowFarTlasHandle =
                g_tlas;
        }

        g_tlasDescriptorHandle =
            g_tlas;
    }


    g_asBuilt =
        true;


    uint64_t totalTriangleCount = 0;


    for(const RTSectionAS* section : orderedSections)
    {
        totalTriangleCount +=
            section->triangleCount;
    }


    if constexpr(PERF_L10_ENABLE_SECTION_REBUILD_LOGS)
    {
        std::stringstream log;

        log
            << "[RT SECTION AS]"
            << " rebuilt=" << rebuiltSectionCount
            << " removed=" << removedSectionCount
            << " instances=" << orderedSections.size()
            << " triangles=" << totalTriangleCount
            << " rebuiltOpaqueTriangles=" << rebuiltOpaqueTriangleCount
            << " rebuiltOmmTriangles=" << rebuiltOmmTriangleCount
            << " rebuiltAlphaTriangles=" << rebuiltAlphaTriangleCount
            << " rebuiltWaterTriangles=" << rebuiltWaterTriangleCount
            << " rebuiltParticleTriangles=" << rebuiltParticleTriangleCount
            << " queued=1"
            << " tlasAddr=0x"
            << std::hex
            << static_cast<unsigned long long>(
                g_tlasDeviceAddress
            );

        RTLog(
            log.str()
        );

        const double perfL10TotalMilliseconds =
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() -
                perfL10RebuildStart
            ).count();

        std::stringstream perfL10Log;
        perfL10Log
            << "[PERF L10 SECTION REBUILD]"
            << " frame=" << g_perfL10FrameSerial
            << " totalCpuMs=" << std::fixed << std::setprecision(3)
            << perfL10TotalMilliseconds
            << " queueIdleMs=" << perfL10QueueIdleMilliseconds
            << " rebuilt=" << rebuiltSectionCount
            << " removed=" << removedSectionCount
            << " instances=" << orderedSections.size()
            << " triangles=" << totalTriangleCount
            << " rebuiltOpaqueTriangles=" << rebuiltOpaqueTriangleCount
            << " rebuiltOmmTriangles=" << rebuiltOmmTriangleCount
            << " rebuiltAlphaTriangles=" << rebuiltAlphaTriangleCount
            << " rebuiltWaterTriangles=" << rebuiltWaterTriangleCount
            << " rebuiltParticleTriangles=" << rebuiltParticleTriangleCount;

        RTLog(
            perfL10Log.str()
        );
    }

    {
        const double tailMs =
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() -
                perfL10AfterBuildLoop
            ).count();

        if(tailMs > g_geometryMaxTailMs)
        {
            g_geometryMaxTailMs = tailMs;
        }

        const double rtxRebuildTotalMs =
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() -
                perfL10RebuildStart
            ).count();

        // 2026-11-23 CPU批⑥：>=15ms 恒打（旧口径）；另加 >=6ms 每 60 帧抽样一条。
        static uint64_t s_geometrySlowSampleFrame = 0u;
        const bool geometrySlowSampled =
            CPUPERF_GEOMETRY_SLOW_SAMPLE &&
            rtxRebuildTotalMs >= 6.0 &&
            g_perfL10FrameSerial >= s_geometrySlowSampleFrame + 60u;

        if(geometrySlowSampled)
        {
            s_geometrySlowSampleFrame = g_perfL10FrameSerial;
        }

        if(rtxRebuildTotalMs >= 15.0 || geometrySlowSampled)
        {
            const auto rtxSegMs =
                [](const std::chrono::steady_clock::time_point& from,
                   const std::chrono::steady_clock::time_point& to)
                {
                    return std::chrono::duration<double, std::milli>(
                        to - from
                    ).count();
                };

            RTLog(
                "[RT GEOMETRY SLOW] frame=" +
                std::to_string(g_perfL10FrameSerial) +
                " total=" + std::to_string(rtxRebuildTotalMs) +
                " sections=" + std::to_string(sectionUpdates.size()) +
                " pre=" + std::to_string(
                    rtxSegMs(perfL10RebuildStart, perfL10BuildLoopStart)) +
                " pCap=" + std::to_string(
                    rtxSegMs(perfL10RebuildStart, rtxPreLoopMarkLog)) +
                " pLog=" + std::to_string(
                    rtxSegMs(rtxPreLoopMarkLog, rtxPreLoopMarkMid)) +
                " pRsv=" + std::to_string(
                    rtxSegMs(rtxPreLoopMarkMid, perfL10BuildLoopStart)) +
                " bld=" + std::to_string(
                    rtxSegMs(perfL10BuildLoopStart, perfL10AfterBuildLoop)) +
                " tail=" + std::to_string(tailMs) +
                " staging=" + std::to_string(
                    rtxSegMs(perfL10AfterBuildLoop, rtxTailAfterStaging)) +
                " stagingMB=" + std::to_string(
                    static_cast<double>(totalStagingBytes) / 1048576.0) +
                " preCmd=" + std::to_string(
                    rtxSegMs(rtxTailAfterStaging, rtxTailBeforeCommandRecord)) +
                " ord=" + std::to_string(
                    rtxSegMs(rtxTailAfterStaging, rtxPreCmdAfterOrdered)) +
                " evict=" + std::to_string(
                    rtxSegMs(rtxPreCmdAfterOrdered, rtxPreCmdAfterEvict)) +
                " inst=" + std::to_string(
                    rtxSegMs(rtxPreCmdAfterEvict, rtxPreCmdAfterInstances)) +
                " tlas=" + std::to_string(
                    rtxSegMs(rtxPreCmdAfterInstances, rtxPreCmdAfterTlas)) +
                " preMisc=" + std::to_string(
                    rtxSegMs(rtxPreCmdAfterTlas, rtxTailBeforeCommandRecord)) +
                " record=" + std::to_string(
                    rtxSegMs(rtxTailBeforeCommandRecord, rtxTailAfterCommandRecord)) +
                " recBlas=" + std::to_string(
                    rtxSegMs(rtxRecBlasStart, rtxRecAfterBlas)) +
                " recCompact=" + std::to_string(
                    rtxSegMs(rtxRecAfterBlas, rtxRecAfterCompact)) +
                " recTlas=" + std::to_string(
                    rtxSegMs(rtxRecAfterCompact, rtxRecAfterTlas)) +
                " recEnd=" + std::to_string(
                    rtxSegMs(rtxRecAfterTlas, rtxTailAfterCommandRecord)) +
                " waits=" + std::to_string(
                    rtxSegMs(rtxTailAfterCommandRecord, rtxTailAfterFenceWait)) +
                " submit=" + std::to_string(
                    rtxSegMs(rtxTailAfterFenceWait, rtxTailAfterSubmit)) +
                " park=" + std::to_string(
                    rtxSegMs(rtxTailAfterSubmit, std::chrono::steady_clock::now())) +
                " qIdle=" + std::to_string(perfL10QueueIdleMilliseconds));
        }
    }

    return true;
}
