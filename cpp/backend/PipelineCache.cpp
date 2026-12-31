// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Orion backend — PipelineCache 模块。
// 2026-11-01 规范化拆分：本文件由单文件 VulkanCore.cpp 机械拆出，
// 函数体保持逐字不变；共享声明见 OrionInternal.h。

#include "OrionInternal.h"
#include "TrackingHooks.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>
#ifdef _WIN32
#include <io.h>
#endif

// 2026-12-30（借鉴 EngineHook sealed.rs + durable.rs）：
// 给磁盘 VkPipelineCache 加上 40B 封印头（magic + version + keyTag + payloadLen + 64-bit 校验）
// 与 PID 临时文件 + _commit(FlushFileBuffers) 落盘顺序，防强杀/TDR 写坏 10 分钟冷编缓存。
// 完全向下兼容既有裸 .bin 缓存（非 ORIONPC1 魔数按旧裸格式读取，不触发冷编）。
// 回退：置 kPIPELINE_CACHE_SEALED_ENVELOPE = false。
static constexpr bool kPIPELINE_CACHE_SEALED_ENVELOPE = true;
static constexpr char kSealedCacheMagic[8] = {
    'O', 'R', 'I', 'O', 'N', 'P', 'C', '1'
};
static constexpr uint32_t kSealedCacheVersion = 1u;

struct SealedPipelineCacheHeader
{
    char magic[8];
    uint32_t version;
    uint32_t reserved;
    uint64_t tag;
    uint64_t payloadLen;
    uint64_t checksum;
};
static_assert(sizeof(SealedPipelineCacheHeader) == 40u,
              "SealedPipelineCacheHeader must be 40 bytes");

static uint64_t rotl64(uint64_t v, int shift)
{
    return (v << shift) | (v >> (64 - shift));
}

// 4-lane 64-bit 字级高速校验（~10+ GB/s，100 MB 缓存仅 ~10 ms），避免逐字节哈希卡落盘。
static uint64_t computeSealedChecksum64(const uint8_t* data, size_t len)
{
    constexpr uint64_t kP1 = 0x9E3779B185EBCA87ull;
    constexpr uint64_t kP2 = 0xC2B2AE3D27D4EB4Full;
    constexpr uint64_t kP3 = 0x165667B19E3779F9ull;
    constexpr uint64_t kP4 = 0x85EBCA77C2B2AE63ull;
    constexpr uint64_t kP5 = 0x27D4EB2F165667C5ull;

    uint64_t h = 0u;
    size_t pos = 0u;

    if(len >= 32u)
    {
        uint64_t v1 = kP1 + kP2;
        uint64_t v2 = kP2;
        uint64_t v3 = 0u;
        uint64_t v4 = 0u - kP1;

        const size_t limit = len - 32u;
        while(pos <= limit)
        {
            uint64_t w0, w1, w2, w3;
            std::memcpy(&w0, data + pos + 0u, 8u);
            std::memcpy(&w1, data + pos + 8u, 8u);
            std::memcpy(&w2, data + pos + 16u, 8u);
            std::memcpy(&w3, data + pos + 24u, 8u);

            v1 = rotl64(v1 + w0 * kP2, 31) * kP1;
            v2 = rotl64(v2 + w1 * kP2, 31) * kP1;
            v3 = rotl64(v3 + w2 * kP2, 31) * kP1;
            v4 = rotl64(v4 + w3 * kP2, 31) * kP1;
            pos += 32u;
        }

        h = rotl64(v1, 1) + rotl64(v2, 7) + rotl64(v3, 12) + rotl64(v4, 18);
        auto mergeLane = [&](uint64_t v)
        {
            v = rotl64(v * kP2, 31) * kP1;
            h ^= v;
            h = h * kP1 + kP4;
        };
        mergeLane(v1);
        mergeLane(v2);
        mergeLane(v3);
        mergeLane(v4);
    }
    else
    {
        h = kP5;
    }

    h += static_cast<uint64_t>(len);

    while(pos + 8u <= len)
    {
        uint64_t w = 0u;
        std::memcpy(&w, data + pos, 8u);
        w = rotl64(w * kP2, 31) * kP1;
        h ^= w;
        h = rotl64(h, 27) * kP1 + kP4;
        pos += 8u;
    }

    while(pos < len)
    {
        h ^= static_cast<uint64_t>(data[pos]) * kP5;
        h = rotl64(h, 11) * kP1;
        ++pos;
    }

    h ^= h >> 33;
    h *= kP2;
    h ^= h >> 29;
    h *= kP3;
    h ^= h >> 32;
    return h;
}

static std::atomic<uint32_t> g_pipelineCacheTmpSeq{0u};

// 2026-11-09：boot 管线编译搬到后台线程后，"每管线成功即落盘"（wrapper 内
// PersistSharedPipelineCacheNow，跑在编译线程）与主线程的帧内 maybePersist /
// 卸载 release 会并发碰同一个 VkPipelineCache 和同一份 blob 文件。
// 整条缓存路径串行化；recursive 因为 PersistNow 内部还要调 persist。
static std::recursive_mutex g_pipelineCacheMutex;
static std::mutex g_pipelineCacheSaveThreadMutex;
static std::thread g_pipelineCacheSaveThread;
static std::atomic<bool> g_pipelineCacheSaveInFlight{false};

static void joinPipelineCacheSaveThread()
{
    std::lock_guard<std::mutex> threadLock(g_pipelineCacheSaveThreadMutex);
    if(g_pipelineCacheSaveThread.joinable())
    {
        g_pipelineCacheSaveThread.join();
    }
}

static bool writePipelineCacheBlobToDisk(
    const std::string& path,
    const std::vector<uint8_t>& blob,
    bool isAsync)
{
    if(path.empty() || blob.empty())
    {
        return false;
    }

    const auto cacheSaveStart =
        std::chrono::steady_clock::now();

    const uint32_t tmpSeq = g_pipelineCacheTmpSeq.fetch_add(1u, std::memory_order_relaxed);
#ifdef _WIN32
    const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
#else
    const unsigned long pid = 0ul;
#endif
    const std::string tmpPath =
        path + "." + std::to_string(pid) + "." + std::to_string(tmpSeq) + ".tmp";
    FILE* file = fopen(tmpPath.c_str(), "wb");
    bool usedTempFile = (file != nullptr);
    if(!usedTempFile)
    {
        file = fopen(path.c_str(), "wb");
    }

    size_t written = 0u;
    bool writeOk = false;
    if(file)
    {
        bool headerOk = true;
        size_t expectedBytes = blob.size();
        if(kPIPELINE_CACHE_SEALED_ENVELOPE)
        {
            SealedPipelineCacheHeader hdr{};
            std::memcpy(hdr.magic, kSealedCacheMagic, sizeof(kSealedCacheMagic));
            hdr.version = kSealedCacheVersion;
            hdr.reserved = 0u;
            hdr.tag = computeSealedChecksum64(
                reinterpret_cast<const uint8_t*>(path.data()),
                path.size()
            );
            hdr.payloadLen = static_cast<uint64_t>(blob.size());
            hdr.checksum = computeSealedChecksum64(blob.data(), blob.size());
            const size_t hdrWritten = fwrite(&hdr, 1, sizeof(hdr), file);
            headerOk = (hdrWritten == sizeof(hdr));
            written += hdrWritten;
            expectedBytes += sizeof(hdr);
        }

        if(headerOk)
        {
            written += fwrite(
                blob.data(),
                1,
                blob.size(),
                file
            );
        }

        const int flushRc = fflush(file);
#ifdef _WIN32
        const int commitRc = (flushRc == 0) ? _commit(_fileno(file)) : -1;
#else
        const int commitRc = 0;
#endif
        const int closeRc = fclose(file);
        writeOk = (headerOk && written == expectedBytes &&
                   flushRc == 0 && commitRc == 0 && closeRc == 0);
        if(usedTempFile)
        {
            if(writeOk)
            {
#ifdef _WIN32
                if(!MoveFileExA(
                       tmpPath.c_str(),
                       path.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
#else
                if(std::rename(tmpPath.c_str(), path.c_str()) != 0)
#endif
                {
                    writeOk = false;
                    std::remove(tmpPath.c_str());
                }
            }
            else
            {
                std::remove(tmpPath.c_str());
            }
        }
    }

    const double cacheSaveMilliseconds =
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - cacheSaveStart
        ).count();

    if(writeOk)
    {
        if(!isAsync)
        {
            fprintf(
                stderr,
                "[PERF PC.1] pipeline cache saved bytes=%zu ms=%.1f\n",
                written,
                cacheSaveMilliseconds
            );
            fflush(stderr);
        }

        RTLog(
            "[PERF PC.1] pipeline cache saved bytes=" +
            std::to_string(written) +
            " ms=" +
            std::to_string(static_cast<long long>(cacheSaveMilliseconds)) +
            (isAsync ? " async=1" : "")
        );
    }
    else
    {
        if(!isAsync)
        {
            fprintf(
                stderr,
                "[PERF PC.1] pipeline cache save failed path=%s\n",
                path.c_str()
            );
            fflush(stderr);
        }

        RTLog(
            "[PERF PC.1] pipeline cache save failed path=" +
            path
        );
    }

    return writeOk;
}

std::string ComputeRTPipelineCacheKey()
{
    const std::string directory =
        GetRTXBackendDirectory();

    if(directory.empty())
    {
        return {};
    }

    uint64_t hash = 1469598103934665603ull;

    const auto fold = [&hash](const void* data, size_t size)
    {
        const unsigned char* bytes =
            static_cast<const unsigned char*>(data);

        for(size_t i = 0; i < size; ++i)
        {
            hash ^= static_cast<uint64_t>(bytes[i]);
            hash *= 1099511628211ull;
        }
    };

    // 2026-11-02：A/B 用盐。
    //
    // 现状数据（[PERF PIPE] kind=rt）：同一份 SPV 命中缓存 182.8 ms；改 SPV 后
    // 全量编译 519 772 / 874 477 / 1 064 060 ms（8m40s ~ 17m44s）。做一次对照实验
    // 若必须改 shader 来换 key，实验成本就是 10~20 分钟起步，无法迭代。
    // 这里允许用环境变量强制一个独立缓存键，从而**不改任何 SPV**复测冷编：
    //   ORION_PC_KEY_SALT=noopt   → 新 key，必然走全量 RT 编译
    //   ORION_PC_KEY_SALT=plain   → 又一新 key
    // 与 ORION_RT_PIPE_NO_OPT / ORION_RT_PIPE_NO_CACHE 组合即可做矩阵。
    // 不设该变量时行为逐位不变（空串也视为未设）。
    {
        const char* keySalt = std::getenv("ORION_PC_KEY_SALT");

        if(keySalt != nullptr && keySalt[0] != '\0')
        {
            static const char saltTag[] = "ORION_PC_KEY_SALT:";

            fold(saltTag, sizeof(saltTag) - 1u);
            fold(keySalt, std::strlen(keySalt));
        }
    }

    for(const char* relative : RT_PIPELINE_SPV_FILES)
    {
        fold(relative, std::strlen(relative));

        const std::string fullPath =
            directory + "\\" + relative;

        std::ifstream f(
            fullPath,
            std::ios::binary |
            std::ios::ate
        );

        if(!f)
        {
            continue;
        }

        const std::streamsize size = f.tellg();

        f.seekg(0, std::ios::beg);

        std::vector<char> bytes(
            size > 0
                ? static_cast<size_t>(size)
                : 0u
        );

        if(!bytes.empty())
        {
            f.read(
                bytes.data(),
                static_cast<std::streamsize>(bytes.size())
            );

            fold(bytes.data(), bytes.size());
        }
    }

    char text[32] = {};

    std::snprintf(
        text,
        sizeof(text),
        "%016llx",
        static_cast<unsigned long long>(hash)
    );

    return std::string(text);
}
std::string GetPipelineCacheFilePath()
{
    static const std::string cachedPath = []() -> std::string
    {
        const std::string directory =
            GetRTXBackendDirectory();

        if(directory.empty())
        {
            return {};
        }

        const std::string key =
            ComputeRTPipelineCacheKey();

        if(key.empty())
        {
            return directory + "\\rtx_pipeline_cache.bin";
        }

        return
            directory +
            "\\rtx_pipeline_cache_" +
            key +
            ".bin";
    }();

    return cachedPath;
}

// 目录里除 keepPath 之外、最近的 maxCount 份 rtx_pipeline_cache*.bin（mtime 降序）。
std::vector<std::string> FindNewestOtherPipelineCaches(
    const std::string& keepPath,
    uint32_t maxCount
)
{
    std::vector<std::string> out;

    const std::string directory = GetRTXBackendDirectory();

    if(directory.empty() || maxCount == 0u)
    {
        return out;
    }

    const std::string pattern =
        directory + "\\rtx_pipeline_cache*.bin";

    WIN32_FIND_DATAA entry = {};
    HANDLE search =
        FindFirstFileA(pattern.c_str(), &entry);

    if(search == INVALID_HANDLE_VALUE)
    {
        return out;
    }

    struct Candidate
    {
        uint64_t writeTime = 0u;
        size_t size = 0u;
        std::string path;
    };

    std::vector<Candidate> candidates;

    do
    {
        if((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        {
            continue;
        }

        const std::string candidatePath =
            directory + "\\" + entry.cFileName;

        if(_stricmp(candidatePath.c_str(), keepPath.c_str()) == 0)
        {
            continue;
        }

        const size_t size =
            (static_cast<size_t>(entry.nFileSizeHigh) << 32) |
            static_cast<size_t>(entry.nFileSizeLow);

        if(size == 0u)
        {
            continue;
        }

        Candidate candidate;
        candidate.writeTime =
            (static_cast<uint64_t>(entry.ftLastWriteTime.dwHighDateTime) << 32) |
            static_cast<uint64_t>(entry.ftLastWriteTime.dwLowDateTime);
        candidate.size = size;
        candidate.path = candidatePath;

        candidates.push_back(std::move(candidate));
    }
    while(FindNextFileA(search, &entry));

    FindClose(search);

    std::sort(
        candidates.begin(),
        candidates.end(),
        [](const Candidate& a, const Candidate& b)
        {
            return a.writeTime > b.writeTime;
        }
    );

    size_t budget = PIPELINE_CACHE_SEED_BUDGET_BYTES;

    for(const Candidate& candidate : candidates)
    {
        if(out.size() >= maxCount)
        {
            break;
        }

        if(candidate.size > budget)
        {
            continue;
        }

        budget -= candidate.size;
        out.push_back(candidate.path);
    }

    return out;
}

// 读一个缓存文件到 outData（0 字节或读失败返回 false）。与 getSharedPipelineCache
// 里读当前键文件用的是同一套逻辑，抽出来共用。
bool LoadPipelineCacheFile(
    const std::string& path,
    std::vector<uint8_t>& outData)
{
    FILE* file = fopen(path.c_str(), "rb");

    if(file == nullptr)
    {
        return false;
    }

    if(fseek(file, 0, SEEK_END) == 0)
    {
        const long size = ftell(file);

        if(size > 0 &&
           fseek(file, 0, SEEK_SET) == 0)
        {
            outData.resize(static_cast<size_t>(size));

            const size_t read = fread(
                outData.data(),
                1,
                outData.size(),
                file
            );

            outData.resize(read);
        }
    }

    fclose(file);

    if(outData.empty())
    {
        return false;
    }

    // 封印头校验（仅识别 ORIONPC1 魔数；历史裸 Vulkan 缓存无缝放行，不触发冷编）。
    if(kPIPELINE_CACHE_SEALED_ENVELOPE &&
       outData.size() >= sizeof(SealedPipelineCacheHeader) &&
       std::memcmp(outData.data(), kSealedCacheMagic, sizeof(kSealedCacheMagic)) == 0)
    {
        SealedPipelineCacheHeader hdr{};
        std::memcpy(&hdr, outData.data(), sizeof(hdr));
        const size_t actualPayload = outData.size() - sizeof(hdr);
        const uint8_t* payloadPtr = outData.data() + sizeof(hdr);

        const bool validVersion = (hdr.version == kSealedCacheVersion);
        const bool validLen = (hdr.payloadLen == static_cast<uint64_t>(actualPayload));
        const bool validHash =
            validVersion && validLen && actualPayload > 0u &&
            (computeSealedChecksum64(payloadPtr, actualPayload) == hdr.checksum);

        if(!validHash)
        {
            RTLogFlushed(
                "[PERF PC.1] corrupt sealed pipeline cache rejected & removed path=" +
                path +
                " ver=" + std::to_string(hdr.version) +
                " expectLen=" + std::to_string(hdr.payloadLen) +
                " actualLen=" + std::to_string(actualPayload)
            );
            outData.clear();
            std::remove(path.c_str());
            return false;
        }

        std::memmove(outData.data(), payloadPtr, actualPayload);
        outData.resize(actualPayload);
    }

    return !outData.empty();
}

// Deletes every rtx_pipeline_cache*.bin except the one this session uses.  That
// includes the unsuffixed name Perf-PC.1/PC.2 wrote, which is how the 78.8 MB
// blob from the keyed build's first launch gets cleared out.
//
// 2026-10-07（Perf-PC.4）：**保留最新的那个旧键文件**，它是下一版缓存的增量种子。
void DeleteStalePipelineCaches()
{
    const std::string keepPath =
        GetPipelineCacheFilePath();

    const std::string directory =
        GetRTXBackendDirectory();

    if(keepPath.empty() || directory.empty())
    {
        return;
    }

    const std::string pattern =
        directory + "\\rtx_pipeline_cache*.bin";

    WIN32_FIND_DATAA entry = {};

    HANDLE search =
        FindFirstFileA(pattern.c_str(), &entry);

    if(search == INVALID_HANDLE_VALUE)
    {
        return;
    }

    size_t removedCount = 0;
    size_t removedBytes = 0;

    const std::vector<std::string> seedKeepPaths =
        FindNewestOtherPipelineCaches(keepPath, PIPELINE_CACHE_KEEP_SEEDS);

    do
    {
        if((entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        {
            continue;
        }

        const std::string candidate =
            directory + "\\" + entry.cFileName;

        if(_stricmp(candidate.c_str(), keepPath.c_str()) == 0)
        {
            continue;
        }

        bool keepAsSeed = false;

        for(const std::string& seedPath : seedKeepPaths)
        {
            if(_stricmp(candidate.c_str(), seedPath.c_str()) == 0)
            {
                keepAsSeed = true;
                break;
            }
        }

        if(keepAsSeed)
        {
            continue;
        }

        const size_t size =
            (static_cast<size_t>(entry.nFileSizeHigh) << 32) |
            static_cast<size_t>(entry.nFileSizeLow);

        if(DeleteFileA(candidate.c_str()))
        {
            ++removedCount;
            removedBytes += size;
        }
    }
    while(FindNextFileA(search, &entry));

    FindClose(search);

    if(removedCount > 0)
    {
        fprintf(
            stderr,
            "[PERF PC.3] stale pipeline caches removed count=%zu bytes=%zu keep=%s\n",
            removedCount,
            removedBytes,
            keepPath.c_str()
        );

        fflush(stderr);

        RTLog(
            "[PERF PC.3] stale pipeline caches removed count=" +
            std::to_string(removedCount) +
            " bytes=" +
            std::to_string(removedBytes)
        );
    }
}
VkPipelineCache getSharedPipelineCache()
{
    std::lock_guard<std::recursive_mutex> lock(g_pipelineCacheMutex);

    if(g_pipelineCache != VK_NULL_HANDLE)
    {
        return g_pipelineCache;
    }

    if(g_device == VK_NULL_HANDLE)
    {
        return VK_NULL_HANDLE;
    }

    std::vector<uint8_t> initialData;

    const std::string path =
        GetPipelineCacheFilePath();

    DeleteStalePipelineCaches();

    if(!path.empty())
    {
        const auto cacheLoadStart =
            std::chrono::steady_clock::now();

        LoadPipelineCacheFile(path, initialData);

        // 2026-11-02 P0（冷编分解）：加载可能是"0 字节新建"，也可能是
        // "96 MiB 读盘 + 驱动校验"，不单独计时就分不清启动时间是花在这里
        // 还是花在 vkCreate*Pipelines 的编译上。
        OrionPipelineLogCachePhase(
            "load",
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - cacheLoadStart
            ).count(),
            initialData.size(),
            path.c_str()
        );
    }

    std::vector<std::string> mergeSeedPaths;

    if(initialData.empty() && !path.empty())
    {
        const std::vector<std::string> seedPaths =
            FindNewestOtherPipelineCaches(path, PIPELINE_CACHE_KEEP_SEEDS);

        if(!seedPaths.empty())
        {
            std::vector<uint8_t> seedData;

            if(LoadPipelineCacheFile(seedPaths[0], seedData))
            {
                initialData.swap(seedData);

                fprintf(
                    stderr,
                    "[PERF PC.4] incremental seed from %s bytes=%zu\n",
                    seedPaths[0].c_str(),
                    initialData.size()
                );

                fflush(stderr);

                RTLog(
                    "[PERF PC.4] incremental seed bytes=" +
                    std::to_string(initialData.size())
                );

                for(size_t i = 1u; i < seedPaths.size(); ++i)
                {
                    mergeSeedPaths.push_back(seedPaths[i]);
                }
            }
        }
    }

    if(initialData.size() > PIPELINE_CACHE_MAX_RESTORE_BYTES)
    {
        fprintf(
            stderr,
            "[PERF PC.3] pipeline cache oversized, starting empty bytes=%zu path=%s\n",
            initialData.size(),
            path.c_str()
        );

        fflush(stderr);

        RTLog(
            "[PERF PC.3] pipeline cache oversized, starting empty bytes=" +
            std::to_string(initialData.size())
        );

        initialData.clear();

        DeleteFileA(path.c_str());
    }

    VkPipelineCacheCreateInfo createInfo{
        VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO
    };

    createInfo.initialDataSize = initialData.size();
    createInfo.pInitialData =
        initialData.empty()
            ? nullptr
            : initialData.data();

    VkResult result = vkCreatePipelineCache(
        g_device,
        &createInfo,
        nullptr,
        &g_pipelineCache
    );

    if(result != VK_SUCCESS && !initialData.empty())
    {
        g_pipelineCache = VK_NULL_HANDLE;
        initialData.clear();

        VkPipelineCacheCreateInfo emptyInfo{
            VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO
        };

        result = vkCreatePipelineCache(
            g_device,
            &emptyInfo,
            nullptr,
            &g_pipelineCache
        );
    }

    if(result != VK_SUCCESS)
    {
        g_pipelineCache = VK_NULL_HANDLE;

        fprintf(
            stderr,
            "[PERF PC.1] vkCreatePipelineCache failed result=%d\n",
            static_cast<int>(result)
        );

        fflush(stderr);

        return VK_NULL_HANDLE;
    }

    if(!initialData.empty())
    {
        fprintf(
            stderr,
            "[PERF PC.1] pipeline cache restored bytes=%zu path=%s\n",
            initialData.size(),
            path.c_str()
        );

        RTLog(
            "[PERF PC.1] pipeline cache restored bytes=" +
            std::to_string(initialData.size())
        );

        // 2026-11-06：把"已落盘字节数"记成刚恢复的那一份。
        //
        // 否则 g_pipelineCachePersistedBytes 一直是 0，于是启动后第一次
        // maybePersistSharedPipelineCache() 必然把**与磁盘上完全相同**的 blob
        // 再原样写一遍。实测（18:10:46 [PERF PC.1] saved bytes=184033829 ms=120）
        // 就是这种空写：大小与 restored 完全一致，120ms 纯浪费。
        // 判据与 maybePersist 里已有的去重口径相同（只比大小，见本文件 :751）。
        // 恢复之后若又创建了新管线（K1/K2、GI-half），blob 大小会变，仍会正常落盘。
        g_pipelineCachePersistedBytes = initialData.size();
    }
    else
    {
        fprintf(
            stderr,
            "[PERF PC.1] pipeline cache created empty path=%s\n",
            path.empty() ? "<none>" : path.c_str()
        );

        RTLog(
            "[PERF PC.1] pipeline cache created empty path=" +
            (path.empty() ? std::string("<none>") : path)
        );
    }

    if(!mergeSeedPaths.empty() && g_pipelineCache != VK_NULL_HANDLE)
    {
        const auto cacheMergeStart =
            std::chrono::steady_clock::now();

        size_t mergedCount = 0u;
        size_t mergedBytes = 0u;

        for(const std::string& seedPath : mergeSeedPaths)
        {
            std::vector<uint8_t> seedData;

            if(!LoadPipelineCacheFile(seedPath, seedData) || seedData.empty())
            {
                continue;
            }

            VkPipelineCacheCreateInfo seedInfo{
                VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO
            };

            seedInfo.initialDataSize = seedData.size();
            seedInfo.pInitialData = seedData.data();

            VkPipelineCache seedCache = VK_NULL_HANDLE;

            if(vkCreatePipelineCache(
                   g_device,
                   &seedInfo,
                   nullptr,
                   &seedCache) != VK_SUCCESS ||
               seedCache == VK_NULL_HANDLE)
            {
                continue;
            }

            if(vkMergePipelineCaches(
                   g_device,
                   g_pipelineCache,
                   1u,
                   &seedCache) == VK_SUCCESS)
            {
                ++mergedCount;
                mergedBytes += seedData.size();
            }

            vkDestroyPipelineCache(g_device, seedCache, nullptr);
        }

        if(mergedCount > 0u)
        {
            fprintf(
                stderr,
                "[PERF PC.5] merged extra seeds count=%zu bytes=%zu\n",
                mergedCount,
                mergedBytes
            );

            fflush(stderr);

            RTLog(
                "[PERF PC.5] merged extra seeds count=" +
                std::to_string(mergedCount) +
                " bytes=" +
                std::to_string(mergedBytes)
            );
        }

        // 2026-11-02 P0：merge 是"把几份大 blob 合进当前 cache"，驱动侧可能很贵；
        // count=0 也要打，否则会误以为没走这条路径。
        OrionPipelineLogCachePhase(
            "merge",
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - cacheMergeStart
            ).count(),
            mergedBytes,
            (std::to_string(mergedCount) + " seeds").c_str()
        );
    }

    fflush(stderr);

    return g_pipelineCache;
}
void persistSharedPipelineCache()
{
    if(g_pipelineCache == VK_NULL_HANDLE || g_device == VK_NULL_HANDLE)
    {
        return;
    }

    size_t blobSize = 0;

    if(vkGetPipelineCacheData(
           g_device,
           g_pipelineCache,
           &blobSize,
           nullptr) != VK_SUCCESS ||
       blobSize == 0)
    {
        return;
    }

    std::vector<uint8_t> blob(blobSize);

    if(vkGetPipelineCacheData(
           g_device,
           g_pipelineCache,
           &blobSize,
           blob.data()) != VK_SUCCESS)
    {
        return;
    }
    blob.resize(blobSize);

    const std::string path =
        GetPipelineCacheFilePath();

    if(path.empty())
    {
        return;
    }

    writePipelineCacheBlobToDisk(path, blob, false);
}
// 2026-11-08：无去抖的同步落盘，供 RT 管线创建包装在每条管线成功后调用。
// 与 maybePersist 共用"大小去重"判据，避免重复写同一份 blob。
void PersistSharedPipelineCacheNow()
{
    joinPipelineCacheSaveThread();

    std::lock_guard<std::recursive_mutex> lock(g_pipelineCacheMutex);

    if(g_pipelineCache == VK_NULL_HANDLE || g_device == VK_NULL_HANDLE)
    {
        return;
    }

    size_t blobSize = 0;

    if(vkGetPipelineCacheData(
           g_device,
           g_pipelineCache,
           &blobSize,
           nullptr) != VK_SUCCESS ||
       blobSize == 0 ||
       blobSize == g_pipelineCachePersistedBytes)
    {
        return;
    }

    persistSharedPipelineCache();

    g_pipelineCachePersistedBytes = blobSize;
}
void maybePersistSharedPipelineCache()
{
    if(g_pipelineCachePersistCountdown > 0u)
    {
        --g_pipelineCachePersistCountdown;

        return;
    }

    g_pipelineCachePersistCountdown =
        PIPELINE_CACHE_PERSIST_INTERVAL;

    if(g_pipelineCacheSaveInFlight.load(std::memory_order_acquire))
    {
        return;
    }

    {
        std::unique_lock<std::recursive_mutex> lock(
            g_pipelineCacheMutex,
            std::try_to_lock
        );
        if(!lock.owns_lock() ||
           g_pipelineCache == VK_NULL_HANDLE ||
           g_device == VK_NULL_HANDLE)
        {
            return;
        }

        size_t blobSize = 0;
        if(vkGetPipelineCacheData(
               g_device,
               g_pipelineCache,
               &blobSize,
               nullptr) != VK_SUCCESS ||
           blobSize == 0 ||
           blobSize == g_pipelineCachePersistedBytes)
        {
            return;
        }
    }

    std::lock_guard<std::mutex> threadLock(g_pipelineCacheSaveThreadMutex);
    if(g_pipelineCacheSaveInFlight.load(std::memory_order_acquire))
    {
        return;
    }
    if(g_pipelineCacheSaveThread.joinable())
    {
        g_pipelineCacheSaveThread.join();
    }

    g_pipelineCacheSaveInFlight.store(true, std::memory_order_release);
    g_pipelineCacheSaveThread = std::thread([]()
    {
        struct InFlightReset
        {
            ~InFlightReset()
            {
                g_pipelineCacheSaveInFlight.store(false, std::memory_order_release);
            }
        } resetGuard;

        std::vector<uint8_t> blob;
        std::string path;
        size_t blobSize = 0;

        {
            std::lock_guard<std::recursive_mutex> lock(g_pipelineCacheMutex);
            if(g_pipelineCache == VK_NULL_HANDLE || g_device == VK_NULL_HANDLE)
            {
                return;
            }

            if(vkGetPipelineCacheData(
                   g_device,
                   g_pipelineCache,
                   &blobSize,
                   nullptr) != VK_SUCCESS ||
               blobSize == 0 ||
               blobSize == g_pipelineCachePersistedBytes)
            {
                return;
            }

            blob.resize(blobSize);
            if(vkGetPipelineCacheData(
                   g_device,
                   g_pipelineCache,
                   &blobSize,
                   blob.data()) != VK_SUCCESS)
            {
                return;
            }
            blob.resize(blobSize);
            path = GetPipelineCacheFilePath();
        }

        if(writePipelineCacheBlobToDisk(path, blob, true))
        {
            std::lock_guard<std::recursive_mutex> lock(g_pipelineCacheMutex);
            if(g_pipelineCache != VK_NULL_HANDLE)
            {
                g_pipelineCachePersistedBytes = blobSize;
            }
        }
    });
}
void releaseSharedPipelineCache()
{
    joinPipelineCacheSaveThread();

    std::lock_guard<std::recursive_mutex> lock(g_pipelineCacheMutex);

    if(g_pipelineCache != VK_NULL_HANDLE)
    {
        persistSharedPipelineCache();

        if(g_device != VK_NULL_HANDLE)
        {
            vkDestroyPipelineCache(
                g_device,
                g_pipelineCache,
                nullptr
            );
        }

        g_pipelineCache = VK_NULL_HANDLE;
        g_pipelineCachePersistedBytes = 0;
        g_pipelineCachePersistCountdown = 60;
    }
}
