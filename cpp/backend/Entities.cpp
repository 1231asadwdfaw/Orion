// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Orion backend — Entities 模块。
// 2026-11-01 规范化拆分：本文件由单文件 VulkanCore.cpp 机械拆出，
// 函数体保持逐字不变；共享声明见 OrionInternal.h。

#include "OrionInternal.h"
#include "TrackingHooks.h"


// -------------------------------------------------------------------------
// 2026-10-09 实体 LabPBR 中性兜底图（binding 63/64）
// -------------------------------------------------------------------------
// 1×1 RGBA8，内容恒为 (0,0,0,255)。存在的唯一理由：descriptor 必须指向合法视图，
// 而"这一槽没有 `_n`/`_s`"要能用**内容**表达（rgb 全 0 ⇒ 着色器判为无贴图）。
// 法线图与高光图的中性值都是 rgb=0 / a=1，所以两处共用同一张图。
// 与 createWaterDetailNormalResources 同一套一次性上传写法（staging + 一次性
// 命令缓冲，跑在 RT 初始化时，不在帧内）。
void createEntityPbrFallbackResources()
{
    if(g_entityPbrFallbackView != VK_NULL_HANDLE)
    {
        return;
    }

    const uint8_t texel[4] = { 0u, 0u, 0u, 255u };

    VkBuffer stagingBuffer = VK_NULL_HANDLE;
    VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
    createBuffer(g_device, g_physicalDevice, sizeof(texel), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        stagingBuffer, stagingMemory);
    void* mapped = nullptr;
    check(vkMapMemory(g_device, stagingMemory, 0u, sizeof(texel), 0u, &mapped),
        "entity pbr fallback staging map failed");
    std::memcpy(mapped, texel, sizeof(texel));
    vkUnmapMemory(g_device, stagingMemory);

    VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    imageInfo.extent = {1u, 1u, 1u};
    imageInfo.mipLevels = 1u;
    imageInfo.arrayLayers = 1u;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    check(vkCreateImage(g_device, &imageInfo, nullptr, &g_entityPbrFallbackImage),
        "entity pbr fallback create image failed");
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(g_device, g_entityPbrFallbackImage, &requirements);
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = findMemoryType(g_physicalDevice, requirements.memoryTypeBits,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    check(vkAllocateMemory(g_device, &allocation, nullptr, &g_entityPbrFallbackMemory),
        "entity pbr fallback allocate failed");
    check(vkBindImageMemory(g_device, g_entityPbrFallbackImage, g_entityPbrFallbackMemory, 0u),
        "entity pbr fallback bind failed");

    VkCommandBufferAllocateInfo commandAllocation{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    commandAllocation.commandPool = g_rtCommandPool;
    commandAllocation.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    commandAllocation.commandBufferCount = 1u;
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    check(vkAllocateCommandBuffers(g_device, &commandAllocation, &commandBuffer),
        "entity pbr fallback command allocation failed");
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(commandBuffer, &begin), "entity pbr fallback command begin failed");

    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = g_entityPbrFallbackImage;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.levelCount = 1u;
    barrier.subresourceRange.layerCount = 1u;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, nullptr, 0u, nullptr, 1u, &barrier);

    VkBufferImageCopy copy{};
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.layerCount = 1u;
    copy.imageExtent = {1u, 1u, 1u};
    vkCmdCopyBufferToImage(commandBuffer, stagingBuffer, g_entityPbrFallbackImage,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &copy);

    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, 0u, 0u, nullptr, 0u, nullptr, 1u, &barrier);

    check(vkEndCommandBuffer(commandBuffer), "entity pbr fallback command end failed");
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1u;
    submit.pCommandBuffers = &commandBuffer;
    check(vkQueueSubmit(g_queue, 1u, &submit, VK_NULL_HANDLE), "entity pbr fallback submit failed");
    check(vkQueueWaitIdle(g_queue), "entity pbr fallback upload wait failed");
    vkFreeCommandBuffers(g_device, g_rtCommandPool, 1u, &commandBuffer);
    vkDestroyBuffer(g_device, stagingBuffer, nullptr);
    vkFreeMemory(g_device, stagingMemory, nullptr);

    VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    viewInfo.image = g_entityPbrFallbackImage;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.subresourceRange.levelCount = 1u;
    viewInfo.subresourceRange.layerCount = 1u;
    check(vkCreateImageView(g_device, &viewInfo, nullptr, &g_entityPbrFallbackView),
        "entity pbr fallback view failed");

    VkSamplerCreateInfo samplerInfo{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = VK_FILTER_NEAREST;
    samplerInfo.minFilter = VK_FILTER_NEAREST;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.minLod = 0.0f;
    samplerInfo.maxLod = 0.0f;
    check(vkCreateSampler(g_device, &samplerInfo, nullptr, &g_entityPbrFallbackSampler),
        "entity pbr fallback sampler failed");

    RTLog("[ENTITY PBR] neutral 1x1 fallback created (normal/specular = rgb 0)");
}
void destroyEntityPbrFallbackResources()
{
    if(g_entityPbrFallbackSampler) vkDestroySampler(g_device, g_entityPbrFallbackSampler, nullptr);
    if(g_entityPbrFallbackView) vkDestroyImageView(g_device, g_entityPbrFallbackView, nullptr);
    if(g_entityPbrFallbackImage) vkDestroyImage(g_device, g_entityPbrFallbackImage, nullptr);
    if(g_entityPbrFallbackMemory) vkFreeMemory(g_device, g_entityPbrFallbackMemory, nullptr);
    g_entityPbrFallbackSampler = VK_NULL_HANDLE;
    g_entityPbrFallbackView = VK_NULL_HANDLE;
    g_entityPbrFallbackImage = VK_NULL_HANDLE;
    g_entityPbrFallbackMemory = VK_NULL_HANDLE;
}

static bool g_thirdPersonPlayerSeenThisFrame = false;
static std::array<float, 3> g_entityCaptureOrigin{};
static std::vector<Vertex> sSlimeShellVertices;
static std::vector<float> sSlimeShellMotion;

// 2026-12-23 (§128): 静态高模物品实体零拷贝 C++ 缓存 + 8 个独立静态 BLAS 分桶。
// 命中时 Java 取消原版 prepareSubmit 且 0 字节 JNI 拷贝；C++ 按桶比对活跃 key 列表，
// 静态集合未变时 0 哈希、0 顶点拷贝、0 Staging、0 BLAS 重建。回退：置 false。
static constexpr bool kSTATIC_ENTITY_GROUP_CACHE_OPT = true;
// 2026-12-25 (§139): 延长静态物品组空闲淘汰时间 180 -> 1800 帧（~30s）并按 60 帧批量淘汰，
// 根治室内多隔间/城区转身导致 bucketRebuilds300f=339~500 逐帧滴漏抖动；
// <=8m 正前交互破坏仍保持 3 帧瞬时移除，>112m 瞬时淘汰。回退：置 false。
// 2026-12-25 (§142A): 静态实体分桶改为 64x64m 周期空间网格（8x4=32 桶，覆盖 512x256m，
// 在 124m 活跃半径内零碰撞重叠）：① 走入新区块时同区块静态实体归入单一桶而非随机打散到 20 桶，
// 大幅压低 bucketRebuilds300f / [RT PHASE SLOW] / [GBLAS SLOW]；② 消除 32 个全城重叠 BLAS AABB，
// 降低全部光追 pass 的 BVH 遍历开销（100% 几何无损）。回退：置 false。
static constexpr bool kSTATIC_BUCKET_SPATIAL_HASH_OPT = true;
static constexpr bool kSTATIC_BUCKET_BATCH_EVICT_OPT = true;
static constexpr size_t kMaxCachedEntityGroupBytes = 256ull * 1024ull * 1024ull;
static constexpr uint64_t kCachedEntityGroupEvictIdleFrames =
    kSTATIC_BUCKET_BATCH_EVICT_OPT ? 1800u : 180u;

struct CachedEntityGroup
{
    std::vector<Vertex> vertices;
    std::vector<int32_t> expectedSlots;
    uint32_t staticBucket = 0u;
    uint64_t lastTouchedFrame = 0u;
    float cx = 0.0f;
    float cy = 0.0f;
    float cz = 0.0f;
    float radius = 0.0f;
};

static std::unordered_map<uint64_t, CachedEntityGroup> g_cachedEntityGroups;
static size_t g_cachedEntityGroupBytes = 0u;
static uint64_t g_staticEntityCacheFrame = 0u;
static std::vector<uint64_t> g_touchedStaticGroupKeys;
static bool g_buildingCachedGroup = false;
static uint64_t g_buildingCachedGroupKey = 0u;
static CachedEntityGroup g_buildingCachedGroupData;
static std::array<std::vector<uint64_t>, ENTITY_RT_STATIC_CACHE_BUCKETS> g_lastStaticBucketKeys;
static uint64_t g_staticCacheLogFrame = 0u;
static uint32_t g_staticCacheRebuildsWindow = 0u;
static uint64_t g_staticCacheActiveVertsLast = 0u;

void clearStaticEntityGroupCacheLocked()
{
    g_cachedEntityGroups.clear();
    g_cachedEntityGroupBytes = 0u;
    g_touchedStaticGroupKeys.clear();
    g_buildingCachedGroup = false;
    g_buildingCachedGroupKey = 0u;
    g_buildingCachedGroupData = CachedEntityGroup{};
    for(uint32_t sb = 0u; sb < ENTITY_RT_STATIC_CACHE_BUCKETS; ++sb)
    {
        g_lastStaticBucketKeys[sb].clear();
        g_chunkMeshes.erase(entityRtStaticBucketKey(sb));
    }
}

static bool updateStaticEntityCacheBucketsLocked(size_t dynVerts)
{
    if constexpr (!kSTATIC_ENTITY_GROUP_CACHE_OPT)
    {
        return false;
    }

    static std::array<std::vector<uint64_t>, ENTITY_RT_STATIC_CACHE_BUCKETS> activeKeys;
    for(auto& bucketKeys : activeKeys)
    {
        bucketKeys.clear();
    }
    for(uint64_t k : g_touchedStaticGroupKeys)
    {
        auto it = g_cachedEntityGroups.find(k);
        if(it == g_cachedEntityGroups.end())
        {
            continue;
        }
        const uint32_t sb = it->second.staticBucket % ENTITY_RT_STATIC_CACHE_BUCKETS;
        activeKeys[sb].push_back(k);
    }

    // 2026-12-23 (§130): 视锥持久化 —— 仅因转头被原版视锥剔除或超距剔除的静态物品
    // 保留在静态 BLAS 桶中，避免每转 1° 触发 10+ MB 整桶重建；同时保证背后反射/阴影不消失。
    // 若物品正对视野中心（dot >= 0.65 且 <= 48m）连续 >= 3 帧消失（被玩家打掉/拿走），立刻移除。
    const float camX = g_entityCaptureOrigin[0];
    const float camY = g_entityCaptureOrigin[1];
    const float camZ = g_entityCaptureOrigin[2];
    float fx = -g_cameraUboHost.viewInverse[8];
    float fy = -g_cameraUboHost.viewInverse[9];
    float fz = -g_cameraUboHost.viewInverse[10];
    const float fLen = std::sqrt(fx * fx + fy * fy + fz * fz);
    if(fLen > 1e-4f)
    {
        fx /= fLen;
        fy /= fLen;
        fz /= fLen;
    }
    else
    {
        fx = 0.0f;
        fy = 0.0f;
        fz = -1.0f;
    }

    // 2026-12-25 (§146A): Stagger static-bucket idle & 96-124m far eviction across
    // 64 frames (1 bucket/frame instead of all 64 buckets simultaneously every 60 frames),
    // eliminating periodic 15-24MB pCap=5ms / staging=1.8ms CPU bursts. Rollback: set false.
    static constexpr bool kSTATIC_BUCKET_STAGGER_EVICT_OPT = true;

    size_t keptByFrustum = 0u;
    for(uint32_t sb = 0u; sb < ENTITY_RT_STATIC_CACHE_BUCKETS; ++sb)
    {
        const bool bucketEvictTurn =
            !kSTATIC_BUCKET_BATCH_EVICT_OPT ||
            (kSTATIC_BUCKET_STAGGER_EVICT_OPT
                ? ((g_staticEntityCacheFrame % ENTITY_RT_STATIC_CACHE_BUCKETS) == sb)
                : ((g_staticEntityCacheFrame % 60u) == 0u));
        auto& keys = activeKeys[sb];
        for(uint64_t prevKey : g_lastStaticBucketKeys[sb])
        {
            auto it = g_cachedEntityGroups.find(prevKey);
            if(it == g_cachedEntityGroups.end())
            {
                continue;
            }
            const CachedEntityGroup& grp = it->second;
            if(grp.lastTouchedFrame == g_staticEntityCacheFrame)
            {
                continue; // 已在本帧 touched 中
            }
            if(g_staticEntityCacheFrame >= grp.lastTouchedFrame + kCachedEntityGroupEvictIdleFrames &&
               bucketEvictTurn)
            {
                continue; // 超时淘汰（按桶错峰 1 桶/帧收口，彻底消除每 60 帧全 64 桶同时爆仓）
            }
            const float dx = grp.cx - camX;
            const float dy = grp.cy - camY;
            const float dz = grp.cz - camZ;
            const float distSq = dx * dx + dy * dy + dz * dz;
            // 2026-12-24/25/26 (§136/§139/§142A/§146A/§154): 20m 远距退避滞回（124->144m 立刻清理、
            // 96->108m 错峰清理），消除 Java 124m 实体追踪边缘每 2 帧进出抖动引发的整桶重建。
            static constexpr bool kSTATIC_BUCKET_3D_SLICE_S154_OPT = true;
            const float immediateEvictDist =
                kSTATIC_BUCKET_3D_SLICE_S154_OPT
                    ? 144.0f
                    : (kSTATIC_BUCKET_SPATIAL_HASH_OPT ? 124.0f : 112.0f);
            const float staggerEvictDist =
                kSTATIC_BUCKET_3D_SLICE_S154_OPT ? 108.0f : 96.0f;
            if(distSq > immediateEvictDist * immediateEvictDist ||
               (distSq > staggerEvictDist * staggerEvictDist && bucketEvictTurn))
            {
                continue; // 远离/传送
            }
            // 2026-12-23 (§132): 仅对玩家实际破坏交互距离 (<= 8m) 且正对视野中心的物体做快速逐出；
            // 超过 8m 的多隔间室内墙后家具被原版遮挡剔除时不再误逐，根治 bucketRebuilds300f 整桶抖动。
            const float dist = std::sqrt(distSq);
            const float cosAng = (dist > 1e-3f) ? ((dx * fx + dy * fy + dz * fz) / dist) : 1.0f;
            const bool inFrontCore = (dist <= 8.0f) && (dist <= grp.radius + 2.0f || cosAng >= 0.65f);
            const uint64_t frontEvictGraceFrames =
                kSTATIC_BUCKET_3D_SLICE_S154_OPT ? 4u : 3u;
            const bool keep = !inFrontCore || (g_staticEntityCacheFrame < grp.lastTouchedFrame + frontEvictGraceFrames);
            if(keep)
            {
                keys.push_back(prevKey);
                ++keptByFrustum;
            }
        }
    }

    bool anyChanged = false;
    uint64_t totalActiveVerts = 0u;
    std::vector<float> zeroMotion;

    for(uint32_t sb = 0u; sb < ENTITY_RT_STATIC_CACHE_BUCKETS; ++sb)
    {
        auto& keys = activeKeys[sb];
        if(keys.size() > 1u)
        {
            std::sort(keys.begin(), keys.end());
            keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
        }

        const uint64_t bucketKey = entityRtStaticBucketKey(sb);
        const bool sameKeys = (keys == g_lastStaticBucketKeys[sb]);
        if(sameKeys)
        {
            auto meshIt = g_chunkMeshes.find(bucketKey);
            if(meshIt != g_chunkMeshes.end())
            {
                totalActiveVerts += meshIt->second.size();
            }
            continue;
        }

        anyChanged = true;
        ++g_staticCacheRebuildsWindow;
        g_lastStaticBucketKeys[sb] = keys;

        if(keys.empty())
        {
            g_chunkMeshes.erase(bucketKey);
            publishDynamicLayerMotion(bucketKey, zeroMotion, 0u, true);
        }
        else
        {
            size_t totalVerts = 0u;
            for(uint64_t k : keys)
            {
                auto it = g_cachedEntityGroups.find(k);
                if(it != g_cachedEntityGroups.end())
                {
                    totalVerts += it->second.vertices.size();
                }
            }
            std::vector<Vertex> merged;
            merged.reserve(totalVerts);
            for(uint64_t k : keys)
            {
                auto it = g_cachedEntityGroups.find(k);
                if(it != g_cachedEntityGroups.end() && !it->second.vertices.empty())
                {
                    merged.insert(
                        merged.end(),
                        it->second.vertices.begin(),
                        it->second.vertices.end());
                }
            }
            totalActiveVerts += merged.size();
            if(merged.empty())
            {
                g_chunkMeshes.erase(bucketKey);
                publishDynamicLayerMotion(bucketKey, zeroMotion, 0u, true);
            }
            else
            {
                const size_t n = merged.size();
                g_chunkMeshes[bucketKey].swap(merged);
                publishDynamicLayerMotion(bucketKey, zeroMotion, n, true);
            }
        }
        g_dirtyDynamicClassKeys.insert(bucketKey);
        g_dirtySectionKeys.insert(bucketKey & SPATIAL_SECTION_KEY_MASK);
    }

    g_staticCacheActiveVertsLast = totalActiveVerts;

    // Periodic idle eviction (every 60 frames) so teleporting / leaving rooms frees memory cleanly.
    // 2026-12-25 (§148): Keep map entries alive for +ENTITY_RT_STATIC_CACHE_BUCKETS+8 frames
    // past kCachedEntityGroupEvictIdleFrames so staggered per-bucket eviction (frame % 64 == sb)
    // drops each bucket cleanly one-by-one instead of all 64 buckets firing simultaneously at % 60 == 0.
    if((g_staticEntityCacheFrame % 60u) == 0u && !g_cachedEntityGroups.empty())
    {
        const uint64_t mapEvictDelay =
            kSTATIC_BUCKET_BATCH_EVICT_OPT
                ? (kCachedEntityGroupEvictIdleFrames + ENTITY_RT_STATIC_CACHE_BUCKETS + 8u)
                : kCachedEntityGroupEvictIdleFrames;
        for(auto it = g_cachedEntityGroups.begin(); it != g_cachedEntityGroups.end(); )
        {
            if(g_staticEntityCacheFrame >= it->second.lastTouchedFrame + mapEvictDelay)
            {
                const size_t bytes = it->second.vertices.size() * sizeof(Vertex);
                g_cachedEntityGroupBytes =
                    (g_cachedEntityGroupBytes >= bytes) ? (g_cachedEntityGroupBytes - bytes) : 0u;
                it = g_cachedEntityGroups.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }

    if(g_staticEntityCacheFrame >= g_staticCacheLogFrame + 300u)
    {
        g_staticCacheLogFrame = g_staticEntityCacheFrame;
        if(totalActiveVerts > 0u || !g_cachedEntityGroups.empty())
        {
            RTLog(
                "[STATIC-ITEM-CACHE] groups=" + std::to_string(g_cachedEntityGroups.size()) +
                " touched=" + std::to_string(g_touchedStaticGroupKeys.size()) +
                " keptFrustum=" + std::to_string(keptByFrustum) +
                " activeVerts=" + std::to_string(totalActiveVerts) +
                " dynVerts=" + std::to_string(dynVerts) +
                " cacheMB=" + std::to_string(static_cast<double>(g_cachedEntityGroupBytes) / 1048576.0) +
                " bucketRebuilds300f=" + std::to_string(g_staticCacheRebuildsWindow));
        }
        g_staticCacheRebuildsWindow = 0u;
    }

    g_touchedStaticGroupKeys.clear();
    return anyChanged;
}

extern "C"
JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_beginCachedEntityGroup(
    JNIEnv*,
    jclass,
    jlong groupKey
)
{
    if constexpr (!kSTATIC_ENTITY_GROUP_CACHE_OPT)
    {
        return;
    }
    std::lock_guard<std::timed_mutex> lock(g_chunkMutex);
    if(!g_entityFrameOpen)
    {
        return;
    }
    g_buildingCachedGroup = true;
    g_buildingCachedGroupKey = static_cast<uint64_t>(groupKey);
    g_buildingCachedGroupData.vertices.clear();
    g_buildingCachedGroupData.expectedSlots.clear();
    g_buildingCachedGroupData.staticBucket = 0u;
    g_buildingCachedGroupData.lastTouchedFrame = g_staticEntityCacheFrame;
}

extern "C"
JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_appendCachedEntityGroupBatch(
    JNIEnv*,
    jclass,
    jlong groupKey,
    jint textureSlot,
    jlong vertexPointer,
    jint vertexCount,
    jint vertexStride
)
{
    if constexpr (!kSTATIC_ENTITY_GROUP_CACHE_OPT)
    {
        return;
    }
    if(textureSlot < 1 ||
       textureSlot > static_cast<jint>(ENTITY_RT_TEXTURE_SLOT_COUNT) ||
       vertexPointer == 0 ||
       vertexCount <= 0 ||
       vertexStride != static_cast<jint>(sizeof(Vertex)) ||
       (vertexCount % 3) != 0)
    {
        return;
    }
    std::lock_guard<std::timed_mutex> lock(g_chunkMutex);
    if(!g_entityFrameOpen || !g_buildingCachedGroup ||
       g_buildingCachedGroupKey != static_cast<uint64_t>(groupKey))
    {
        return;
    }
    const Vertex* source = reinterpret_cast<const Vertex*>(vertexPointer);
    const size_t oldSize = g_buildingCachedGroupData.vertices.size();
    g_buildingCachedGroupData.vertices.resize(oldSize + static_cast<size_t>(vertexCount));
    const float originX = g_entityCaptureOrigin[0];
    const float originY = g_entityCaptureOrigin[1];
    const float originZ = g_entityCaptureOrigin[2];
    for(int index = 0; index < vertexCount; ++index)
    {
        Vertex vertex = source[index];
        vertex.x += originX;
        vertex.y += originY;
        vertex.z += originZ;
        vertex.materialId = 0.0f;
        const float incomingPad2 = source[index].pad2;
        const float classFraction =
            incomingPad2 > 0.0f ? (incomingPad2 - std::round(incomingPad2)) : 0.0f;
        vertex.pad2 = incomingPad2 > 0.0f
            ? (static_cast<float>(textureSlot) + classFraction)
            : 0.0f;
        g_buildingCachedGroupData.vertices[oldSize + static_cast<size_t>(index)] = vertex;
    }
    g_buildingCachedGroupData.expectedSlots.push_back(static_cast<int32_t>(textureSlot));
}

extern "C"
JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_commitCachedEntityGroup(
    JNIEnv*,
    jclass,
    jlong groupKey
)
{
    if constexpr (!kSTATIC_ENTITY_GROUP_CACHE_OPT)
    {
        return JNI_FALSE;
    }
    std::lock_guard<std::timed_mutex> lock(g_chunkMutex);
    const uint64_t key = static_cast<uint64_t>(groupKey);
    if(!g_entityFrameOpen || !g_buildingCachedGroup || g_buildingCachedGroupKey != key)
    {
        g_buildingCachedGroup = false;
        return JNI_FALSE;
    }
    g_buildingCachedGroup = false;
    if(g_buildingCachedGroupData.vertices.empty())
    {
        return JNI_FALSE;
    }

    const size_t newBytes = g_buildingCachedGroupData.vertices.size() * sizeof(Vertex);
    if(newBytes > kMaxCachedEntityGroupBytes)
    {
        g_entityFrameVertices.insert(
            g_entityFrameVertices.end(),
            g_buildingCachedGroupData.vertices.begin(),
            g_buildingCachedGroupData.vertices.end());
        g_entityFrameMotion.resize(g_entityFrameVertices.size() * 3u, 0.0f);
        g_buildingCachedGroupData.vertices.clear();
        return JNI_FALSE;
    }

    // Evict oldest unused groups if adding this group would exceed budget.
    if(g_cachedEntityGroupBytes + newBytes > kMaxCachedEntityGroupBytes)
    {
        for(auto it = g_cachedEntityGroups.begin(); it != g_cachedEntityGroups.end(); )
        {
            if(it->second.lastTouchedFrame < g_staticEntityCacheFrame)
            {
                const size_t b = it->second.vertices.size() * sizeof(Vertex);
                g_cachedEntityGroupBytes =
                    (g_cachedEntityGroupBytes >= b) ? (g_cachedEntityGroupBytes - b) : 0u;
                it = g_cachedEntityGroups.erase(it);
                if(g_cachedEntityGroupBytes + newBytes <= kMaxCachedEntityGroupBytes)
                {
                    break;
                }
            }
            else
            {
                ++it;
            }
        }
    }
    if(g_cachedEntityGroupBytes + newBytes > kMaxCachedEntityGroupBytes)
    {
        g_entityFrameVertices.insert(
            g_entityFrameVertices.end(),
            g_buildingCachedGroupData.vertices.begin(),
            g_buildingCachedGroupData.vertices.end());
        g_entityFrameMotion.resize(g_entityFrameVertices.size() * 3u, 0.0f);
        g_buildingCachedGroupData.vertices.clear();
        return JNI_FALSE;
    }

    // Compute deterministic 16m world-cell spatial bucket 0..7.
    double sx = 0.0, sy = 0.0, sz = 0.0;
    const size_t n = g_buildingCachedGroupData.vertices.size();
    const size_t step = (n > 24u) ? (n / 24u) : 1u;
    size_t samples = 0u;
    for(size_t i = 0u; i < n; i += step)
    {
        sx += g_buildingCachedGroupData.vertices[i].x;
        sy += g_buildingCachedGroupData.vertices[i].y;
        sz += g_buildingCachedGroupData.vertices[i].z;
        ++samples;
    }
    const double invS = samples > 0u ? (1.0 / static_cast<double>(samples)) : 1.0;
    const float cx = static_cast<float>(sx * invS);
    const float cy = static_cast<float>(sy * invS);
    const float cz = static_cast<float>(sz * invS);
    float maxR2 = 0.0f;
    for(size_t i = 0u; i < n; i += step)
    {
        const float dx = g_buildingCachedGroupData.vertices[i].x - cx;
        const float dy = g_buildingCachedGroupData.vertices[i].y - cy;
        const float dz = g_buildingCachedGroupData.vertices[i].z - cz;
        const float r2 = dx * dx + dy * dy + dz * dz;
        if(r2 > maxR2) maxR2 = r2;
    }
    g_buildingCachedGroupData.cx = cx;
    g_buildingCachedGroupData.cy = cy;
    g_buildingCachedGroupData.cz = cz;
    g_buildingCachedGroupData.radius = std::sqrt(maxR2);
    const int gx = static_cast<int>(std::floor((sx * invS) * (1.0 / 16.0)));
    const int gy = static_cast<int>(std::floor((sy * invS) * (1.0 / 16.0)));
    const int gz = static_cast<int>(std::floor((sz * invS) * (1.0 / 16.0)));
    uint32_t h =
        (static_cast<uint32_t>(gx) * 73856093u) ^
        (static_cast<uint32_t>(gy) * 19349663u) ^
        (static_cast<uint32_t>(gz) * 83492791u);
    h ^= (h >> 16u);
    if constexpr (kSTATIC_BUCKET_SPATIAL_HASH_OPT && ENTITY_RT_STATIC_CACHE_BUCKETS == 256u)
    {
        // 2026-12-26 (§154): 8x8x4 周期 32x32x12m 3D 空间网格（256x256m XZ 零回绕碰撞，
        // 纵向每 12m 切分 4 个楼层桶），彻底打散摩天大楼 126.9k 三角 / 18.3MB 单桶。
        const int32_t cellX = static_cast<int32_t>(std::floor(cx * (1.0f / 32.0f)));
        const int32_t cellZ = static_cast<int32_t>(std::floor(cz * (1.0f / 32.0f)));
        const int32_t cellY = static_cast<int32_t>(std::floor(cy * (1.0f / 12.0f)));
        g_buildingCachedGroupData.staticBucket =
            (static_cast<uint32_t>(cellX) & 7u) |
            ((static_cast<uint32_t>(cellZ) & 7u) << 3u) |
            ((static_cast<uint32_t>(cellY) & 3u) << 6u);
    }
    else if constexpr (kSTATIC_BUCKET_SPATIAL_HASH_OPT && ENTITY_RT_STATIC_CACHE_BUCKETS == 128u)
    {
        // 2026-12-26 (§158): 8x8x2 周期 32x32x32m 3D 空间网格（256x256m XZ 零回绕碰撞，
        // 纵向每 32m 切分上下 2 个楼层桶），平衡打散摩天大楼单桶与压低 TLAS 实例数。
        const int32_t cellX = static_cast<int32_t>(std::floor(cx * (1.0f / 32.0f)));
        const int32_t cellZ = static_cast<int32_t>(std::floor(cz * (1.0f / 32.0f)));
        const int32_t cellY = static_cast<int32_t>(std::floor(cy * (1.0f / 32.0f)));
        g_buildingCachedGroupData.staticBucket =
            (static_cast<uint32_t>(cellX) & 7u) |
            ((static_cast<uint32_t>(cellZ) & 7u) << 3u) |
            ((static_cast<uint32_t>(cellY) & 1u) << 6u);
    }
    else if constexpr (kSTATIC_BUCKET_SPATIAL_HASH_OPT && ENTITY_RT_STATIC_CACHE_BUCKETS == 64u)
    {
        // 2026-12-25 (§144): 8x8 周期 32x32m 空间网格（256x256m 周期，124m 活跃半径内零碰撞），
        // 把高密市中心单桶峰值从 39.8k 三角 / 9.6MB 再压降 4 倍至 ~10k / 2.4MB。
        const int32_t cellX = static_cast<int32_t>(std::floor(cx * (1.0f / 32.0f)));
        const int32_t cellZ = static_cast<int32_t>(std::floor(cz * (1.0f / 32.0f)));
        g_buildingCachedGroupData.staticBucket =
            (static_cast<uint32_t>(cellX) & 7u) | ((static_cast<uint32_t>(cellZ) & 7u) << 3u);
    }
    else if constexpr (kSTATIC_BUCKET_SPATIAL_HASH_OPT && ENTITY_RT_STATIC_CACHE_BUCKETS == 32u)
    {
        const int32_t cellX = static_cast<int32_t>(std::floor(cx * (1.0f / 64.0f)));
        const int32_t cellZ = static_cast<int32_t>(std::floor(cz * (1.0f / 64.0f)));
        g_buildingCachedGroupData.staticBucket =
            (static_cast<uint32_t>(cellX) & 7u) | ((static_cast<uint32_t>(cellZ) & 3u) << 3u);
    }
    else
    {
        g_buildingCachedGroupData.staticBucket = h % ENTITY_RT_STATIC_CACHE_BUCKETS;
    }
    g_buildingCachedGroupData.lastTouchedFrame = g_staticEntityCacheFrame;

    auto oldIt = g_cachedEntityGroups.find(key);
    if(oldIt != g_cachedEntityGroups.end())
    {
        const size_t oldBytes = oldIt->second.vertices.size() * sizeof(Vertex);
        g_cachedEntityGroupBytes =
            (g_cachedEntityGroupBytes >= oldBytes) ? (g_cachedEntityGroupBytes - oldBytes) : 0u;
    }
    g_cachedEntityGroups[key] = std::move(g_buildingCachedGroupData);
    g_cachedEntityGroupBytes += newBytes;
    g_buildingCachedGroupData = CachedEntityGroup{};
    g_touchedStaticGroupKeys.push_back(key);
    return JNI_TRUE;
}

extern "C"
JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_discardCachedEntityGroup(
    JNIEnv*,
    jclass,
    jlong groupKey
)
{
    std::lock_guard<std::timed_mutex> lock(g_chunkMutex);
    if(g_buildingCachedGroup && g_buildingCachedGroupKey == static_cast<uint64_t>(groupKey))
    {
        if(!g_buildingCachedGroupData.vertices.empty() && g_entityFrameOpen)
        {
            g_entityFrameVertices.insert(
                g_entityFrameVertices.end(),
                g_buildingCachedGroupData.vertices.begin(),
                g_buildingCachedGroupData.vertices.end());
            g_entityFrameMotion.resize(g_entityFrameVertices.size() * 3u, 0.0f);
        }
        g_buildingCachedGroup = false;
        g_buildingCachedGroupData.vertices.clear();
        g_buildingCachedGroupData.expectedSlots.clear();
    }
}

extern "C"
JNIEXPORT jboolean JNICALL Java_com_example_vulkan_NativeVulkan_touchCachedEntityGroup(
    JNIEnv* env,
    jclass,
    jlong groupKey,
    jintArray expectedSlotsArr,
    jint slotCount
)
{
    if constexpr (!kSTATIC_ENTITY_GROUP_CACHE_OPT)
    {
        return JNI_FALSE;
    }
    if(slotCount <= 0 || expectedSlotsArr == nullptr)
    {
        return JNI_FALSE;
    }
    int32_t stackSlots[16];
    std::vector<int32_t> heapSlots;
    int32_t* slotPtr = stackSlots;
    if(slotCount > 16)
    {
        heapSlots.resize(static_cast<size_t>(slotCount));
        slotPtr = heapSlots.data();
    }
    env->GetIntArrayRegion(expectedSlotsArr, 0, slotCount, reinterpret_cast<jint*>(slotPtr));

    std::lock_guard<std::timed_mutex> lock(g_chunkMutex);
    if(!g_entityFrameOpen)
    {
        return JNI_FALSE;
    }
    const uint64_t key = static_cast<uint64_t>(groupKey);
    auto it = g_cachedEntityGroups.find(key);
    if(it == g_cachedEntityGroups.end())
    {
        return JNI_FALSE;
    }
    const auto& stored = it->second.expectedSlots;
    if(static_cast<int32_t>(stored.size()) != slotCount)
    {
        return JNI_FALSE;
    }
    for(int32_t i = 0; i < slotCount; ++i)
    {
        if(stored[static_cast<size_t>(i)] != slotPtr[i])
        {
            return JNI_FALSE;
        }
    }
    it->second.lastTouchedFrame = g_staticEntityCacheFrame;
    g_touchedStaticGroupKeys.push_back(key);
    return JNI_TRUE;
}

extern "C"
JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_clearCachedEntityGroups(
    JNIEnv*,
    jclass
)
{
    std::lock_guard<std::timed_mutex> lock(g_chunkMutex);
    clearStaticEntityGroupCacheLocked();
}

extern "C"
JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_beginEntityFrameAt(
    JNIEnv*,
    jclass,
    jfloat captureX,
    jfloat captureY,
    jfloat captureZ
)
{
    std::lock_guard<std::timed_mutex> lock(g_chunkMutex);
    g_thirdPersonPlayerSeenThisFrame = false;
    g_entityCaptureOrigin = {captureX, captureY, captureZ};
    if(g_cameraUboMapped)
    {
        const CameraUBO* camera =
            static_cast<const CameraUBO*>(g_cameraUboMapped);
        g_dynamicCaptureCameraX = camera->viewInverse[12];
        g_dynamicCaptureCameraY = camera->viewInverse[13];
        g_dynamicCaptureCameraZ = camera->viewInverse[14];
    }
    else
    {
        g_dynamicCaptureCameraX = 0.0f;
        g_dynamicCaptureCameraY = 0.0f;
        g_dynamicCaptureCameraZ = 0.0f;
    }
    g_entityFrameVertices.clear();
    sSlimeShellVertices.clear();
    sSlimeShellMotion.clear();
    g_localPlayerFrameVertices.clear();
    g_handFrameVertices.clear();
    g_entityFrameMotion.clear();
    g_localPlayerFrameMotion.clear();
    g_handFrameMotion.clear();
    ++g_staticEntityCacheFrame;
    g_touchedStaticGroupKeys.clear();
    g_buildingCachedGroup = false;
    g_entityFrameOpen = true;
}

extern "C"
JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_uploadEntityBatch(
    JNIEnv*,
    jclass,
    jint textureSlot,
    jlong vertexPointer,
    jint vertexCount,
    jint vertexStride,
    jlong motionPointer
)
{
    if(
        textureSlot < 1 ||
        textureSlot > static_cast<jint>(ENTITY_RT_TEXTURE_SLOT_COUNT) ||
        vertexPointer == 0 ||
        vertexCount <= 0 ||
        vertexStride != static_cast<jint>(sizeof(Vertex)) ||
        (vertexCount % 3) != 0
    )
    {
        return;
    }

    std::lock_guard<std::timed_mutex> lock(g_chunkMutex);
    if(!g_entityFrameOpen)
    {
        return;
    }

    const Vertex* source =
        reinterpret_cast<const Vertex*>(vertexPointer);

    const float* motionSource = motionPointer != 0
        ? reinterpret_cast<const float*>(motionPointer)
        : nullptr;

    // pad1 编码批次归属（Java 侧 EntityRtCapture.emit 写入）：
    //   0.0 = 普通实体 / -1.0 = 自发光 / +1.0 = 本地玩家代理 / +2.0 = 第一人称手部 /
    //   +3.0 = 第一人称自发光手部 / +4.0 = 第三人称本地玩家 / +5.0 = 第三人称自发光本地玩家
    const bool thirdPersonLocalPlayer = source[0].pad1 > 3.5f;
    const bool handBatch = !thirdPersonLocalPlayer && source[0].pad1 > 1.5f;
    const bool handEmissive = handBatch && source[0].pad1 > 2.5f;
    const bool localPlayerProxy =
        !thirdPersonLocalPlayer && !handBatch && source[0].pad1 > 0.5f;
    if(thirdPersonLocalPlayer)
    {
        g_thirdPersonPlayerSeenThisFrame = true;
    }
    // Only the outer slime model uses a block-atlas UV and gel profile 3.
    const bool slimeShell = source[0].materialId == 2.3f && source[0].pad2 == 0.0f &&
                            source[0].pad1 == 0.0f;
    std::vector<Vertex>& target = slimeShell ? sSlimeShellVertices : handBatch
        ? g_handFrameVertices
        : (localPlayerProxy ? g_localPlayerFrameVertices : g_entityFrameVertices);
    std::vector<float>& motionTarget = slimeShell ? sSlimeShellMotion : handBatch
        ? g_handFrameMotion
        : (localPlayerProxy ? g_localPlayerFrameMotion : g_entityFrameMotion);
    const size_t oldSize = target.size();
    target.resize(
        oldSize + static_cast<size_t>(vertexCount)
    );
    motionTarget.resize(
        (oldSize + static_cast<size_t>(vertexCount)) * 3u,
        0.0f
    );

    // Hand vertices are relative to the RT camera. World entities are relative to
    // Minecraft's capture origin and must stay anchored when the RT camera bobs.
    const float originX = handBatch ? g_dynamicCaptureCameraX : g_entityCaptureOrigin[0];
    const float originY = handBatch ? g_dynamicCaptureCameraY : g_entityCaptureOrigin[1];
    const float originZ = handBatch ? g_dynamicCaptureCameraZ : g_entityCaptureOrigin[2];
    for(int index = 0; index < vertexCount; ++index)
    {
        Vertex vertex = source[index];
        vertex.x += originX;
        vertex.y += originY;
        vertex.z += originZ;
        vertex.materialId = slimeShell ? 2.3f : 0.0f;
        if(handBatch)
        {
            vertex.pad1 = handEmissive ? -1.0f : 0.0f;
        }
        else if(localPlayerProxy)
        {
            vertex.pad1 = 0.0f;
        }
        else if(thirdPersonLocalPlayer)
        {
            vertex.pad1 = (vertex.pad1 > 4.5f) ? -1.0f : 0.0f;
        }
        const float incomingPad2 = source[index].pad2;
        // EntityRtCapture uses slot - 1/32 for skin. Match the shader's
        // nearest-slot decode: floor would move skin to the next descriptor.
        const float classFraction =
            incomingPad2 > 0.0f
                ? incomingPad2 - std::round(incomingPad2)
                : 0.0f;
        // 2026-11-26：pad2 == 0 是 Java 侧显式声明的「图集材质」批次（掉落物/展示框物品/
        // 手持物/活塞方块等，Sampler0 = 方块图集）。保持 0 ⇒ rchit/rahit 的 encodedTextureSlot
        // 为 0 ⇒ 走地形材质路径（blockAtlas + LabPBR _n/_s + POM），资源包的物品 PBR 才生效；
        // 其余实体贴图照旧写成 textureSlot + class/32。
        vertex.pad2 = incomingPad2 > 0.0f
            ? static_cast<float>(textureSlot) + classFraction
            : 0.0f;
        target[oldSize + static_cast<size_t>(index)] = vertex;

        if(motionSource != nullptr)
        {
            const size_t motionIndex =
                (oldSize + static_cast<size_t>(index)) * 3u;
            motionTarget[motionIndex + 0u] = motionSource[index * 3 + 0];
            motionTarget[motionIndex + 1u] = motionSource[index * 3 + 1];
            motionTarget[motionIndex + 2u] = motionSource[index * 3 + 2];
        }
    }
}

// 2026-11-12：实体层分桶（ORION_ENTITY_LAYER_BUCKETS，默认 1 = 逐位保持旧行为）。
//
// 一个桶 = 一个独立的 g_chunkMeshes 条目 = 一个独立 BLAS。按 textureSlot 取模分桶，
// 这样"转动的那一件物品"只会脏自己那一桶。
namespace
{
// 2026-12-16 Single-Digit FPS Fix: Default 16 buckets + 16m spatial chunk-cell bucketing
// prevents all block-atlas entities (slot==0) from piling into a single 32K-tri world-spanning
// BLAS (false = rollback to legacy textureSlot % 8).
static constexpr bool kENTITY_SPATIAL_BUCKET_OPT = true;
// 2026-12-21 高压城区无损优化：
//   1) 取消依赖实时相机坐标的 36m 近/远分裂，全 16 桶按纯世界坐标 16m 网格稳定哈希，
//      杜绝移动时静态 BlockEntity 跨近/远桶搬家触发双方全量 BLAS BUILD，且大城区单桶减半；
//   2) 脏判哈希对经 (world - cam) + cam 还原的 x/y/z 做 1/1024 格（~0.98mm）量化防 ULP 假脏，
//      其余 u/v/rgba/matId/pad1/pad2 按原始位精确哈希；命中变更时仍上传未量化的精确 float32 顶点。
// 回退：置 false 恢复旧近/远 36m 切分与原始位哈希。
static constexpr bool kENTITY_WORLD_STABLE_BUCKET_OPT = true;

uint64_t hashEntityVerticesStable(const std::vector<Vertex>& payload)
{
    uint64_t h = 0xCBF29CE484222325ull ^
        (static_cast<uint64_t>(payload.size()) * 0x9E3779B97F4A7C15ull);
    constexpr uint64_t kPrime = 0x100000001B3ull;

    for(const Vertex& v : payload)
    {
        const uint64_t qx = static_cast<uint64_t>(
            static_cast<int64_t>(std::llround(static_cast<double>(v.x) * 1024.0)));
        const uint64_t qy = static_cast<uint64_t>(
            static_cast<int64_t>(std::llround(static_cast<double>(v.y) * 1024.0)));
        const uint64_t qz = static_cast<uint64_t>(
            static_cast<int64_t>(std::llround(static_cast<double>(v.z) * 1024.0)));

        uint64_t tail0 = 0u, tail1 = 0u, tail2 = 0u, tail3 = 0u;
        uint32_t tail4 = 0u;
        const uint8_t* raw = reinterpret_cast<const uint8_t*>(&v.u);
        std::memcpy(&tail0, raw + 0u, 8u);
        std::memcpy(&tail1, raw + 8u, 8u);
        std::memcpy(&tail2, raw + 16u, 8u);
        std::memcpy(&tail3, raw + 24u, 8u);
        std::memcpy(&tail4, raw + 32u, 4u);

        h = (h ^ qx) * kPrime;
        h = (h ^ qy) * kPrime;
        h = (h ^ qz) * kPrime;
        h = (h ^ tail0) * kPrime;
        h = (h ^ tail1) * kPrime;
        h = (h ^ tail2) * kPrime;
        h = (h ^ tail3) * kPrime;
        h = (h ^ static_cast<uint64_t>(tail4)) * kPrime;
    }

    h ^= h >> 33u;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33u;
    return h;
}

uint32_t entityLayerBuckets()
{
    static const uint32_t value = []()
    {
        const char* raw = std::getenv("ORION_ENTITY_LAYER_BUCKETS");
        long parsed = raw
            ? std::strtol(raw, nullptr, 10)
            : (kENTITY_SPATIAL_BUCKET_OPT ? 16L : 8L);

        if(parsed < 1L)
        {
            parsed = 1L;
        }
        if(parsed > static_cast<long>(ENTITY_RT_LAYER_MAX_BUCKETS))
        {
            parsed = static_cast<long>(ENTITY_RT_LAYER_MAX_BUCKETS);
        }

        return static_cast<uint32_t>(parsed);
    }();

    return value;
}

// 返回 true = 至少一个桶变了（调用方需要置 g_entityRebuildRequested）。
bool updateEntityLayerBucketed()
{
    const uint32_t buckets = entityLayerBuckets();

    static std::vector<std::vector<Vertex>> sVerts(ENTITY_RT_LAYER_MAX_BUCKETS);
    static std::vector<std::vector<float>> sMotion(ENTITY_RT_LAYER_MAX_BUCKETS);
    static uint64_t sHash[ENTITY_RT_LAYER_MAX_BUCKETS] = {};
    static bool sHashValid[ENTITY_RT_LAYER_MAX_BUCKETS] = {};
    static size_t sCount[ENTITY_RT_LAYER_MAX_BUCKETS] = {};

    for(uint32_t b = 0u; b < buckets; ++b)
    {
        sVerts[b].clear();
        sMotion[b].clear();
    }

    const size_t count = g_entityFrameVertices.size();
    const size_t motionCount = g_entityFrameMotion.size();
    const size_t triVertCount = (count / 3u) * 3u;

    // Keep spatial locality, but publish both ranges from the same animation frame.
    // The payload hash below still skips unchanged geometry.
    const bool useNearFarSplit =
        kENTITY_SPATIAL_BUCKET_OPT && !kENTITY_WORLD_STABLE_BUCKET_OPT && buckets >= 16u;
    const uint32_t nearBuckets = useNearFarSplit ? (buckets / 2u) : buckets;
    const uint32_t farBuckets = useNearFarSplit ? (buckets - nearBuckets) : 0u;
    const float camX = g_dynamicCaptureCameraX;
    const float camY = g_dynamicCaptureCameraY;
    const float camZ = g_dynamicCaptureCameraZ;
    constexpr float kNearEntityDistSq = 36.0f * 36.0f;

    for(size_t i = 0u; i < triVertCount; i += 3u)
    {
        uint32_t bucket = 0u;
        bool isFarBucket = false;
        if(kENTITY_SPATIAL_BUCKET_OPT && buckets > 1u)
        {
            const Vertex& v0 = g_entityFrameVertices[i];
            const Vertex& v1 = g_entityFrameVertices[i + 1u];
            const Vertex& v2 = g_entityFrameVertices[i + 2u];
            const float cx = (v0.x + v1.x + v2.x) * (1.0f / 3.0f);
            const float cy = (v0.y + v1.y + v2.y) * (1.0f / 3.0f);
            const float cz = (v0.z + v1.z + v2.z) * (1.0f / 3.0f);
            if(useNearFarSplit)
            {
                const float dx = cx - camX;
                const float dy = cy - camY;
                const float dz = cz - camZ;
                isFarBucket = (dx * dx + dy * dy + dz * dz) > kNearEntityDistSq;
            }
            const float invCell = isFarBucket ? (1.0f / 32.0f) : (1.0f / 16.0f);
            const int gx = static_cast<int>(std::floor(cx * invCell));
            const int gy = static_cast<int>(std::floor(cy * invCell));
            const int gz = static_cast<int>(std::floor(cz * invCell));
            uint32_t h =
                (static_cast<uint32_t>(gx) * 73856093u) ^
                (static_cast<uint32_t>(gy) * 19349663u) ^
                (static_cast<uint32_t>(gz) * 83492791u);
            h ^= (h >> 16u);
            bucket = isFarBucket
                ? (nearBuckets + (h % farBuckets))
                : (h % nearBuckets);
        }
        else
        {
            const int slot = static_cast<int>(std::round(g_entityFrameVertices[i].pad2));
            bucket = slot > 0
                ? (static_cast<uint32_t>(slot) % buckets)
                : 0u;
        }

        auto& dstVerts = sVerts[bucket];
        auto& dstMotion = sMotion[bucket];
        for(size_t v = 0u; v < 3u; ++v)
        {
            const size_t idx = i + v;
            dstVerts.push_back(g_entityFrameVertices[idx]);

            const size_t base = idx * 3u;
            if(base + 2u < motionCount)
            {
                dstMotion.push_back(g_entityFrameMotion[base + 0u]);
                dstMotion.push_back(g_entityFrameMotion[base + 1u]);
                dstMotion.push_back(g_entityFrameMotion[base + 2u]);
            }
            else
            {
                dstMotion.push_back(0.0f);
                dstMotion.push_back(0.0f);
                dstMotion.push_back(0.0f);
            }
        }
    }

    bool anyChanged = false;

    for(uint32_t b = 0u; b < buckets; ++b)
    {
        const uint64_t key = entityRtBucketKey(b);
        const size_t size = sVerts[b].size();
        const auto it = g_chunkMeshes.find(key);

        const uint64_t hash = kENTITY_WORLD_STABLE_BUCKET_OPT
            ? hashEntityVerticesStable(sVerts[b])
            : hashVertexPayload(sVerts[b]);
        const bool changed =
            it == g_chunkMeshes.end()
                ? size != 0u
                : !(sHashValid[b] && sHash[b] == hash && sCount[b] == size &&
                    it->second.size() == size);

        if(changed)
        {
            anyChanged = true;

            if(size == 0u)
            {
                if(it != g_chunkMeshes.end())
                {
                    g_chunkMeshes.erase(it);
                }
                sHashValid[b] = false;
            }
            else
            {
                std::vector<Vertex>& cached = g_chunkMeshes[key];
                cached.swap(sVerts[b]);
                sHash[b] = hash;
                sHashValid[b] = true;
                sCount[b] = size;
            }
        }

        // motion 必须跟着桶一起发，否则 MV 会错层
        const bool motionReset =
            publishDynamicLayerMotion(key, sMotion[b], size, changed);
        if(changed || motionReset)
        {
            g_dirtyDynamicClassKeys.insert(key);
            g_dirtySectionKeys.insert(key & SPATIAL_SECTION_KEY_MASK);
        }
        anyChanged = anyChanged || motionReset;
    }

    g_entityFrameVertices.clear();
    g_entityFrameMotion.clear();

    return anyChanged;
}
}  // namespace

extern "C"
JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_endEntityFrame(
    JNIEnv*,
    jclass
)
{
    std::lock_guard<std::timed_mutex> lock(g_chunkMutex);
    if(!g_entityFrameOpen)
    {
        return;
    }

    g_entityFrameOpen = false;

    // =====================================================
    // 2026-11-12 实例化第 2 步的**自检**：ORION_ENTITY_INSTANCE_TEST=N（N>=2）。
    //
    // 用现有实体层几何做端到端验证：登记 N 组"单位矩阵 + 沿 X 每 2 格偏移"的实例变换，
    // 实体应当被复制成 N 份。能复制 ⇒ 实例矩阵链路（C++ → TLAS → rchit 的
    // gl_ObjectToWorldEXT）整条是通的；否则问题就定位在这一段。
    // 默认不设 = 不注册 = 完全走原来的单实例单位矩阵路径。
    // =====================================================
    {
        static const int sInstanceTestCopies = []()
        {
            const char* raw = std::getenv("ORION_ENTITY_INSTANCE_TEST");
            int parsed = raw ? std::atoi(raw) : 0;

            if(parsed < 0)
            {
                parsed = 0;
            }
            if(parsed > 8)
            {
                parsed = 8;
            }

            return parsed;
        }();

        if(sInstanceTestCopies >= 2)
        {
            std::vector<float>& transforms =
                g_entityMeshInstances[ENTITY_RT_LAYER_KEY];

            if(transforms.size() != static_cast<size_t>(sInstanceTestCopies) * 12u)
            {
                transforms.clear();
                transforms.reserve(static_cast<size_t>(sInstanceTestCopies) * 12u);

                for(int copy = 0; copy < sInstanceTestCopies; ++copy)
                {
                    const float offsetX = static_cast<float>(copy) * 2.0f;

                    transforms.push_back(1.0f);
                    transforms.push_back(0.0f);
                    transforms.push_back(0.0f);
                    transforms.push_back(offsetX);

                    transforms.push_back(0.0f);
                    transforms.push_back(1.0f);
                    transforms.push_back(0.0f);
                    transforms.push_back(0.0f);

                    transforms.push_back(0.0f);
                    transforms.push_back(0.0f);
                    transforms.push_back(1.0f);
                    transforms.push_back(0.0f);
                }

                // ⚠ 必须同时置 worldGeometryDirty：Frame.cpp 只在
                // `g_worldGeometryDirty` 为真时才去看 entityRebuildRequested。
                // 只置后者 ⇒ 静态场景（实体哈希不变）下永远不重建 ⇒ 实例永远不生效。
                g_worldGeometryDirty.store(true, std::memory_order_release);
                g_entityRebuildRequested.store(true, std::memory_order_release);
                RTLog(
                    "[INSTANCE TEST] entity layer x" +
                    std::to_string(sInstanceTestCopies)
                );
            }

            // 注册可能早于实体层几何出现（进世界头几帧），所以前若干帧持续置脏，
            // 保证至少触发一次带实例的 TLAS 重建。仅自检路径。
            static int sInstanceTestBootFrames = 0;
            if(sInstanceTestBootFrames < 60)
            {
                ++sInstanceTestBootFrames;
                g_worldGeometryDirty.store(true, std::memory_order_release);
                g_entityRebuildRequested.store(true, std::memory_order_release);
            }
        }
    }

    // #16 探针：帧间隔 24-93ms 而 recordFrameCommand 只 1-12ms，怀疑点在
    // Java→JNI 每帧全量 FNV。此计时只在超过 3ms 时打 [PERF L10 STALL]，
    // 不超 = 该嫌疑排除。
    // 2026-11-12：分桶模式（>1）下实体层由 updateEntityLayerBucketed 全权处理：
    // 它自己按桶算哈希、按桶更新 g_chunkMeshes、按桶发 motion，所以这里跳过整层哈希。
    const size_t dynVertsThisFrame = g_entityFrameVertices.size();
    const bool useBuckets = entityLayerBuckets() > 1u;
    const bool bucketChanged = useBuckets ? updateEntityLayerBucketed() : false;
    const bool staticCacheChanged = updateStaticEntityCacheBucketsLocked(dynVertsThisFrame);

    uint64_t entityFrameHash = 0u;
    uint64_t localPlayerFrameHash = 0u;
    uint64_t handFrameHash = 0u;
    // 2026-11-23 CPU批①：开关打开时不再算整层哈希，改为与缓存层逐字节判等。
    bool entitySameByBytes = false;
    bool localPlayerSameByBytes = false;
    bool handSameByBytes = false;
    if constexpr(CPUPERF_ENTITY_MEMCMP_CHANGE)
    {
        PerfL10StallTimer compareTimer("entityFrameVertexCompare");
        (void)compareTimer;

        const auto cachedEntity = g_chunkMeshes.find(ENTITY_RT_LAYER_KEY);
        const auto cachedLocalPlayer = g_chunkMeshes.find(LOCAL_PLAYER_RT_LAYER_KEY);
        const auto cachedHand = g_chunkMeshes.find(HAND_RT_LAYER_KEY);

        entitySameByBytes =
            !useBuckets &&
            cachedEntity != g_chunkMeshes.end() &&
            sameVertexPayloadParallel(cachedEntity->second, g_entityFrameVertices);
        localPlayerSameByBytes =
            cachedLocalPlayer != g_chunkMeshes.end() &&
            sameVertexPayloadParallel(cachedLocalPlayer->second, g_localPlayerFrameVertices);
        handSameByBytes =
            cachedHand != g_chunkMeshes.end() &&
            sameVertexPayloadParallel(cachedHand->second, g_handFrameVertices);
    }
    else
    {
    PERF_L10_TIME_STALL("entityFrameVertexHash", {
        entityFrameHash = useBuckets ? 0u : hashVertexPayload(g_entityFrameVertices);
        localPlayerFrameHash = hashVertexPayload(g_localPlayerFrameVertices);
        handFrameHash = hashVertexPayload(g_handFrameVertices);
    });
    }

    const auto currentEntity = g_chunkMeshes.find(ENTITY_RT_LAYER_KEY);
    const auto currentLocalPlayer = g_chunkMeshes.find(LOCAL_PLAYER_RT_LAYER_KEY);
    const bool entityChanged = useBuckets
        ? false
        : (currentEntity == g_chunkMeshes.end()
            ? !g_entityFrameVertices.empty()
            : !(CPUPERF_ENTITY_MEMCMP_CHANGE
                ? entitySameByBytes
                : (g_entityCachedHashValid &&
                   g_entityCachedHash == entityFrameHash &&
                   currentEntity->second.size() == g_entityFrameVertices.size())));
    const bool localPlayerChanged = currentLocalPlayer == g_chunkMeshes.end()
        ? !g_localPlayerFrameVertices.empty()
        : !(CPUPERF_ENTITY_MEMCMP_CHANGE
            ? localPlayerSameByBytes
            : (g_localPlayerCachedHashValid &&
               g_localPlayerCachedHash == localPlayerFrameHash &&
               currentLocalPlayer->second.size() ==
                   g_localPlayerFrameVertices.size()));

    // 2026-11-06：手部层改为与实体层同口径的指纹判等。
    //
    // 旧写法是 `!g_handFrameVertices.empty()`（原注释称"顶点是相机相对的、每帧都在
    // 变"），但 uploadEntityBatch 在构造时已经把相机位置加回世界空间（见本文件的
    // `vertex.x += g_dynamicCaptureCameraX`），所以"相机不动 + 手部动画静止"（站立、
    // 看物品栏、AFK、暂停）时这一层的世界坐标逐位不变，指纹必然命中。
    // 而 handChanged 会把 g_entityRebuildRequested 置真（见下方 requestRebuild 段），
    // Frame.cpp 的帧首又让它**绕过** 10 帧静默窗直接 rebuildWorldGeometry(24) ⇒
    // 手里有东西时整轮世界几何重建退化成每帧执行（全部段遍历 + 全量 sort +
    // role 表重写 + TLAS 全量 BUILD）。判等成本：手部顶点只有几十~几百个，
    // FNV 8 字节步进 < 20µs。
    const auto currentHand = g_chunkMeshes.find(HAND_RT_LAYER_KEY);
    const bool handChanged = currentHand == g_chunkMeshes.end()
        ? !g_handFrameVertices.empty()
        : !(CPUPERF_ENTITY_MEMCMP_CHANGE
            ? handSameByBytes
            : (g_handCachedHashValid &&
               g_handCachedHash == handFrameHash &&
               currentHand->second.size() == g_handFrameVertices.size()));

    // 观测（2026-11-06）：每 300 次 endEntityFrame 打一行手部层判等命中率。
    // 走 RTLog（缓冲、不 flush、不 fprintf），稳态开销可忽略；只用来确认这次改动
    // 是否真的把"每帧全量重建"变成了"静止时跳过"。
    {
        static uint32_t sHandProbeFrames = 0u;
        static uint32_t sHandProbeChanged = 0u;

        ++sHandProbeFrames;
        if(handChanged)
        {
            ++sHandProbeChanged;
        }

        if(sHandProbeFrames >= 300u)
        {
            RTLog(
                "[HAND LAYER] frames=" + std::to_string(sHandProbeFrames) +
                " changed=" + std::to_string(sHandProbeChanged) +
                " unchanged=" +
                std::to_string(sHandProbeFrames - sHandProbeChanged));
            sHandProbeFrames = 0u;
            sHandProbeChanged = 0u;
        }
    }

    // 分桶模式下 motion 已由 updateEntityLayerBucketed 按桶发布
    const bool entityMotionReset = useBuckets
        ? false
        : publishDynamicLayerMotion(
            ENTITY_RT_LAYER_KEY,
            g_entityFrameMotion,
            g_entityFrameVertices.size(),
            entityChanged
        );
    const bool localPlayerMotionReset =
        publishDynamicLayerMotion(
            LOCAL_PLAYER_RT_LAYER_KEY,
            g_localPlayerFrameMotion,
            g_localPlayerFrameVertices.size(),
            localPlayerChanged
        );
    const bool handMotionReset =
        publishDynamicLayerMotion(
            HAND_RT_LAYER_KEY,
            g_handFrameMotion,
            g_handFrameVertices.size(),
            handChanged
        );

    // Publish separately so ordinary entities keep their opaque primary hit path.
    const auto shell = g_chunkMeshes.find(SLIME_SHELL_LAYER_KEY);
    const size_t shellCount = sSlimeShellVertices.size();
    const bool shellChanged = shell == g_chunkMeshes.end()
        ? shellCount != 0
        : shellCount == 0 || shell->second.size() != shellCount ||
          !sameVertexPayloadParallel(shell->second, sSlimeShellVertices);
    if(shellChanged)
    {
        if(shellCount == 0)
            g_chunkMeshes.erase(shell);
        else
            g_chunkMeshes[SLIME_SHELL_LAYER_KEY].swap(sSlimeShellVertices);
    }
    const bool shellMotionReset = (shellChanged || shellCount != 0) &&
        publishDynamicLayerMotion(SLIME_SHELL_LAYER_KEY, sSlimeShellMotion, shellCount, shellChanged);
    const bool shellDirty = shellChanged || shellMotionReset;
    if(shellDirty)
    {
        g_dirtyDynamicClassKeys.insert(SLIME_SHELL_LAYER_KEY);
        g_dirtySectionKeys.insert(SLIME_SHELL_LAYER_KEY & SPATIAL_SECTION_KEY_MASK);
    }

    const bool changed =
        shellDirty || bucketChanged || staticCacheChanged ||
        entityChanged ||
        localPlayerChanged ||
        handChanged ||
        entityMotionReset ||
        localPlayerMotionReset ||
        handMotionReset;

    if(
        !changed &&
        !g_localPlayerASUpdatePending &&
        !g_dynamicRTASUpdatePending
    )
    {
        return;
    }

    if(entityChanged)
    {
        if(g_entityFrameVertices.empty())
        {
            g_chunkMeshes.erase(ENTITY_RT_LAYER_KEY);
            g_entityCachedHashValid = false;
        }
        else
        {
            std::vector<Vertex>& cached =
                g_chunkMeshes[ENTITY_RT_LAYER_KEY];
            cached.swap(g_entityFrameVertices);

            g_entityCachedHash = entityFrameHash;
            g_entityCachedHashValid = true;

            g_entityFrameVertices.clear();
        }
    }

    if(localPlayerChanged)
    {
        if(g_localPlayerFrameVertices.empty())
        {
            g_chunkMeshes.erase(LOCAL_PLAYER_RT_LAYER_KEY);
            g_localPlayerCachedHashValid = false;
        }
        else
        {
            std::vector<Vertex>& cached =
                g_chunkMeshes[LOCAL_PLAYER_RT_LAYER_KEY];
            cached.swap(g_localPlayerFrameVertices);

            g_localPlayerCachedHash = localPlayerFrameHash;
            g_localPlayerCachedHashValid = true;

            g_localPlayerFrameVertices.clear();
        }
    }

    if(handChanged)
    {
        if(g_handFrameVertices.empty())
        {
            // 手部层消失（切第三人称 / 打开物品栏）：旧写法会把上一次的几何永远
            // 留在表里，现在与实体层同口径地删掉。
            g_chunkMeshes.erase(HAND_RT_LAYER_KEY);
            g_handCachedHashValid = false;
        }
        else
        {
            std::vector<Vertex>& cached = g_chunkMeshes[HAND_RT_LAYER_KEY];
            cached.swap(g_handFrameVertices);

            g_handCachedHash = handFrameHash;
            g_handCachedHashValid = true;
        }

        g_handFrameVertices.clear();
    }

    if(!useBuckets && (entityChanged || entityMotionReset))
    {
        g_dirtyDynamicClassKeys.insert(ENTITY_RT_LAYER_KEY);
    }
    if(localPlayerChanged || localPlayerMotionReset)
    {
        g_dirtyDynamicClassKeys.insert(LOCAL_PLAYER_RT_LAYER_KEY);
    }
    if(handChanged || handMotionReset)
    {
        g_dirtyDynamicClassKeys.insert(HAND_RT_LAYER_KEY);
    }

    bool requestRebuild =
        requestDynamicRTASRebuild(shellDirty || bucketChanged || staticCacheChanged || entityChanged || entityMotionReset);
    const bool handDirtyNow = handChanged || handMotionReset;
    const bool thirdPersonImmediate =
        g_thirdPersonPlayerSeenThisFrame &&
        (bucketChanged || staticCacheChanged || entityChanged || entityMotionReset);

    if(handDirtyNow)
    {
        g_dirtySectionKeys.insert(ENTITY_RT_SPATIAL_KEY);
        markWorldGeometryDirty(false);
        g_handRebuildRequested.store(true, std::memory_order_release);
    }
    if(thirdPersonImmediate)
    {
        requestRebuild = true;
        g_thirdPersonImmediateRebuild.store(true, std::memory_order_release);
    }
    if(localPlayerChanged || localPlayerMotionReset)
    {
        g_localPlayerASUpdatePending = true;
    }

    bool localPlayerDueNow = false;
    if(g_localPlayerASUpdatePending)
    {
        const bool firstUpdate =
            g_lastLocalPlayerASUpdateFrame == UINT64_MAX;
        const bool updateDue =
            firstUpdate ||
            g_perfL10FrameSerial >=
                g_lastLocalPlayerASUpdateFrame +
                LOCAL_PLAYER_AS_UPDATE_INTERVAL;
        if(updateDue)
        {
            requestRebuild = true;
            localPlayerDueNow = true;
            g_localPlayerASUpdatePending = false;
            g_lastLocalPlayerASUpdateFrame = g_perfL10FrameSerial;
        }
    }

    if(requestRebuild &&
       (localPlayerChanged || g_localPlayerASUpdatePending))
    {
        localPlayerDueNow = true;
        g_localPlayerASUpdatePending = false;
        g_lastLocalPlayerASUpdateFrame = g_perfL10FrameSerial;
    }

    if(requestRebuild)
    {
        if(!useBuckets || localPlayerDueNow)
        {
            g_dirtySectionKeys.insert(ENTITY_RT_SPATIAL_KEY);
        }
        markWorldGeometryDirty(false);
        g_entityRebuildRequested.store(true, std::memory_order_release);
    }
}

extern "C"
JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_updateEntityTexture(
    JNIEnv*,
    jclass,
    jint textureSlot,
    jlong imageView,
    jlong sampler
)
{
    if(
        textureSlot < 1 ||
        textureSlot > static_cast<jint>(ENTITY_RT_TEXTURE_SLOT_COUNT) ||
        imageView == 0 ||
        sampler == 0
    )
    {
        return;
    }

    const uint32_t slot = static_cast<uint32_t>(textureSlot - 1);
    const VkImageView newView = reinterpret_cast<VkImageView>(imageView);
    const VkSampler newSampler = reinterpret_cast<VkSampler>(sampler);

    if(
        g_entityTextureViews[slot] != newView ||
        g_entityTextureSamplers[slot] != newSampler
    )
    {
        g_entityTextureViews[slot] = newView;
        g_entityTextureSamplers[slot] = newSampler;
        g_entityTexturesDirty = true;
    }
}

extern "C"
JNIEXPORT void JNICALL Java_com_example_vulkan_NativeVulkan_updateEntityPbrTexture(
    JNIEnv*,
    jclass,
    jint textureSlot,
    jlong normalView,
    jlong normalSampler,
    jlong specularView,
    jlong specularSampler
)
{
    if(
        textureSlot < 1 ||
        textureSlot > static_cast<jint>(ENTITY_RT_TEXTURE_SLOT_COUNT)
    )
    {
        return;
    }

    const uint32_t slot = static_cast<uint32_t>(textureSlot - 1);
    const VkImageView newNormalView = reinterpret_cast<VkImageView>(normalView);
    const VkSampler newNormalSampler = reinterpret_cast<VkSampler>(normalSampler);
    const VkImageView newSpecularView = reinterpret_cast<VkImageView>(specularView);
    const VkSampler newSpecularSampler = reinterpret_cast<VkSampler>(specularSampler);

    if(
        g_entityNormalViews[slot] != newNormalView ||
        g_entityNormalSamplers[slot] != newNormalSampler ||
        g_entitySpecularViews[slot] != newSpecularView ||
        g_entitySpecularSamplers[slot] != newSpecularSampler
    )
    {
        g_entityNormalViews[slot] = newNormalView;
        g_entityNormalSamplers[slot] = newNormalSampler;
        g_entitySpecularViews[slot] = newSpecularView;
        g_entitySpecularSamplers[slot] = newSpecularSampler;
        g_entityPbrTexturesDirty = true;
    }
}
