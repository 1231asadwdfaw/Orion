// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.lod;

import com.example.client.compat.VoxyCompat;
import com.example.client.compat.dh.DhBridge;
import com.example.client.config.RTXSettingsConfig;
import com.example.vulkan.NativeVulkan;
import net.minecraft.client.Minecraft;
import net.minecraft.client.multiplayer.ClientChunkCache;
import net.minecraft.client.multiplayer.ClientLevel;
import net.minecraft.client.multiplayer.ServerData;
import net.minecraft.client.server.IntegratedServer;
import net.minecraft.core.Holder;
import net.minecraft.core.QuartPos;
import net.minecraft.nbt.CompoundTag;
import net.minecraft.resources.ResourceKey;
import net.minecraft.server.level.ChunkMap;
import net.minecraft.server.level.ServerLevel;
import net.minecraft.world.level.ChunkPos;
import net.minecraft.world.level.Level;
import net.minecraft.world.level.LevelHeightAccessor;
import net.minecraft.world.level.biome.Biome;
import net.minecraft.world.level.biome.BiomeResolver;
import net.minecraft.world.level.biome.BiomeSource;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.chunk.ChunkGenerator;
import net.minecraft.world.level.chunk.LevelChunk;
import net.minecraft.world.level.chunk.PalettedContainerFactory;
import net.minecraft.world.level.chunk.status.ChunkStatus;
import net.minecraft.world.level.levelgen.FlatLevelSource;
import net.minecraft.world.level.levelgen.Heightmap;
import net.minecraft.world.level.levelgen.RandomState;
import net.minecraft.world.level.storage.LevelResource;
import net.minecraft.world.phys.Vec3;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Path;
import java.util.Arrays;
import java.util.HashMap;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ConcurrentLinkedQueue;
import java.util.concurrent.PriorityBlockingQueue;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;
import java.util.function.BooleanSupplier;

/**
 * Orion 内置 3A 远景 LOD 统一调度器（Phase 1：单引擎 5 级光栅架构）。
 * <p>
 * 本调度器驱动 L0–L2 真 3D 贪心合并体素与 L3–L4 表面网格，
 * 打包为 8-Byte/Quad 经 {@code NativeVulkan.submitOrionLodColumnQuads} 送入 Vulkan 5
 * 分区 SSBO 池。近场占用掩码由原生端 recordOrionLodPass 根据当帧地形生成。
 * </p>
 */
public final class OrionLodManager {

    private static final int MAX_LIVE_CAPTURE_PER_FRAME = 2;
    private static final long MAX_CAPTURE_NS_PER_FRAME = 300_000L;
    private static final int MAX_PENDING_REAL_CHUNKS = 2048;
    private static final int MAX_PENDING_COLUMNS_PER_LANE = 8192;
    private static final int MAX_LIVE_CHUNKS = 256;
    private static final int MAX_MCA_CHUNKS = 1024;

    private static final int[] XZ_STEP = { 1, 2, 4, 8, 16, 32, 64 };
    private static final int[] Y_STEP = { 1, 1, 1, 1, 1, 1, 1 };
    // Match the parent centre thresholds in FarVoxelRt.cpp.
    private static final int L5_START = 4864, L6_START = 9216;
    private static final boolean BRICK_RT_ENABLED = true;
    // Phase 2.5 纯 Brick RT 模式：跳过旧光栅 Quad 贪心构网与磁盘 Quad 缓存，提速 ~2x
    private static final boolean BRICK_RT_PURE_MODE = BRICK_RT_ENABLED;

    private static final ConcurrentLinkedQueue<Long> PENDING_LIVE_CHUNKS = new ConcurrentLinkedQueue<>();
    private static final Set<Long> PENDING_LIVE_SET = ConcurrentHashMap.newKeySet();
    private static final ConcurrentHashMap<Long, OrionVoxelLodMesher.Chunk3DData> LIVE_CHUNKS = new ConcurrentHashMap<>(
            256);
    private static final ConcurrentHashMap<Long, OrionVoxelLodMesher.Chunk3DData> MCA_CHUNKS = new ConcurrentHashMap<>(
            64);

    private static final PriorityBlockingQueue<ColTask> NEAR_QUEUE = new PriorityBlockingQueue<>();
    private static final PriorityBlockingQueue<ColTask> FAR_QUEUE = new PriorityBlockingQueue<>();
    private static final Set<Long> GEN_SCHEDULED_KEYS = ConcurrentHashMap.newKeySet();

    private static final ConcurrentLinkedQueue<SeedProbe> SEED_VERIFY_QUEUE = new ConcurrentLinkedQueue<>();
    private static final AtomicInteger SEED_CHECK_SAMPLES = new AtomicInteger(0);
    private static final AtomicLong SEED_CHECK_ERROR_SUM = new AtomicLong(0L);
    private static final AtomicBoolean SEED_MATCHES_WORLD = new AtomicBoolean(true);

    private static final AtomicLong WORLD_EPOCH = new AtomicLong(1L);
    private static final AtomicLong GEN_EPOCH = new AtomicLong(1L);

    private static final Map<Integer, Integer> FLAT_Y_HISTOGRAM = new HashMap<>(16);
    private static volatile int calibratedFlatTopY = Integer.MIN_VALUE;
    private static volatile int calibratedGrassTintRgb = 0x91BD59;
    private static int flatYSamples = 0;
    private static int flatWaitTicks = 0;

    private static volatile boolean workersStarted = false;
    private static volatile GenContext currentGenContext = null;

    private static String lastWorldKey = "";
    private static boolean lastEnabled = false;
    private static int lastMaxDistChunks = -1;
    private static int lastQuality = -1;
    private static int lastNeuralMode = -1;
    private static int lastAtlasGeneration = -1;
    private static long frameCounter = 0L;
    private static int lastPlanChunkX = Integer.MIN_VALUE;
    private static int lastPlanChunkZ = Integer.MIN_VALUE;
    private static boolean planIncomplete = false;
    // 上次完整扫描的精确中心。驱逐、队列饱和或规划重置后不得复用覆盖范围。
    private static double lastPlanX = Double.NaN;
    private static double lastPlanZ = Double.NaN;
    private static int lastPlanVanillaRd = -1;
    private static long lastPlanGenEpoch = -1L;
    private static final AtomicInteger LOGGED_NEAR = new AtomicInteger(0);
    private static final AtomicInteger LOGGED_FAR = new AtomicInteger(0);
    private static final AtomicInteger LOGGED_ERR = new AtomicInteger(0);

    private OrionLodManager() {
    }

    private record SeedProbe(long epoch, int wx, int wz, int realTopY) {
    }

    private record GenContext(
            long epoch,
            ServerLevel serverLevel,
            ChunkGenerator generator,
            ChunkMap chunkMap,
            RandomState randomState,
            BiomeResolver biomeResolver,
            LevelHeightAccessor heightAccessor,
            PalettedContainerFactory palFactory,
            OrionDirectMcaReader directMcaReader,
            int seaLevel,
            int dimKind,
            boolean isFlat,
            int flatTopY,
            int flatTopRgb,
            int flatMatId) {
    }

    private static final class ColTask implements Comparable<ColTask> {
        final long epoch;
        final long genEpoch;
        final int lod;
        final int colX;
        final int colZ;
        final int priorityTier;
        final double sortDistSq;
        final double distSq;
        final GenContext ctx;

        ColTask(long epoch, long genEpoch, int lod, int colX, int colZ, int priorityTier, double sortDistSq, double distSq, GenContext ctx) {
            this.epoch = epoch;
            this.genEpoch = genEpoch;
            this.lod = lod;
            this.colX = colX;
            this.colZ = colZ;
            this.priorityTier = priorityTier;
            this.sortDistSq = sortDistSq;
            this.distSq = distSq;
            this.ctx = ctx;
        }

        @Override
        public int compareTo(ColTask o) {
            if (this.lod <= 1 && o.lod <= 1) {
                // Tier 0: 贴边内圈 L1（~1.5s 秒封边界零空洞）→ Tier 1: L0 1m 真方块/真树 → Tier 2: 外圈 L1
                int c = Integer.compare(this.priorityTier, o.priorityTier);
                if (c != 0) {
                    return c;
                }
                c = Double.compare(this.sortDistSq, o.sortDistSq);
                return c != 0 ? c : Double.compare(this.distSq, o.distSq);
            }
            int c = Double.compare(this.distSq, o.distSq);
            return c != 0 ? c : Integer.compare(this.lod, o.lod);
        }
    }

    public static void onChunkLoaded(int chunkX, int chunkZ) {
        if (!RTXSettingsConfig.isBuiltinLodEnabled() || DhBridge.active() || VoxyCompat.available()) {
            return;
        }
        long key = ChunkPos.pack(chunkX, chunkZ);
        if (PENDING_LIVE_SET.size() >= MAX_PENDING_REAL_CHUNKS) {
            return;
        }
        if (PENDING_LIVE_SET.add(key)) {
            PENDING_LIVE_CHUNKS.offer(key);
        }
    }

    /**
     * 玩家修改方块时通知 LOD 失效对应 L0/L1 磁盘缓存槽位并刷新实况区块快照，
     * 建筑/挖矿后飞远时自动更新远景体素与持久化缓存。
     */
    public static void onChunkModified(int chunkX, int chunkZ) {
        if (!RTXSettingsConfig.isBuiltinLodEnabled() || DhBridge.active() || VoxyCompat.available()) {
            return;
        }
        final long cKey = ChunkPos.pack(chunkX, chunkZ);
        LIVE_CHUNKS.remove(cKey);
        MCA_CHUNKS.remove(cKey);
        if (PENDING_LIVE_SET.size() < MAX_PENDING_REAL_CHUNKS && PENDING_LIVE_SET.add(cKey)) {
            PENDING_LIVE_CHUNKS.offer(cKey);
        }
        final int col0X = Math.floorDiv(chunkX, 2);
        final int col0Z = Math.floorDiv(chunkZ, 2);
        final int col1X = Math.floorDiv(chunkX, 4);
        final int col1Z = Math.floorDiv(chunkZ, 4);
        OrionLodBrickCache.invalidate(0, col0X, col0Z);
        OrionLodBrickCache.invalidate(1, col1X, col1Z);
        GEN_SCHEDULED_KEYS.remove(packColKey(0, col0X, col0Z));
        GEN_SCHEDULED_KEYS.remove(packColKey(1, col1X, col1Z));
        planIncomplete = true;
    }

    public static void onSettingsChanged() {
        lastPlanChunkX = Integer.MIN_VALUE;
        lastPlanChunkZ = Integer.MIN_VALUE;
        planIncomplete = false;
    }

    public static void reset() {
        WORLD_EPOCH.incrementAndGet();
        final GenContext old = currentGenContext;
        currentGenContext = null;
        if (old != null && old.directMcaReader != null) {
            old.directMcaReader.close();
        }
        lastWorldKey = "";
        lastEnabled = false;
        resetPlannerState();
        OrionVoxelLodEngine.reset();
        OrionLodQuadCache.flushAll();
        OrionLodQuadCache.setCacheRoot(null);
        OrionLodBrickCache.flushAll();
        OrionLodBrickCache.setCacheRoot(null);
        if (NativeVulkan.isLoaded()) {
            NativeVulkan.clearOrionLod();
        }
    }

    private static void resetPlannerState() {
        OrionLodVertical.report(true);
        GEN_EPOCH.incrementAndGet();
        lastPlanChunkX = Integer.MIN_VALUE;
        lastPlanChunkZ = Integer.MIN_VALUE;
        planIncomplete = false;
        PENDING_LIVE_CHUNKS.clear();
        PENDING_LIVE_SET.clear();
        LIVE_CHUNKS.clear();
        MCA_CHUNKS.clear();
        NEAR_QUEUE.clear();
        FAR_QUEUE.clear();
        GEN_SCHEDULED_KEYS.clear();
        SEED_VERIFY_QUEUE.clear();
        SEED_CHECK_SAMPLES.set(0);
        SEED_CHECK_ERROR_SUM.set(0L);
        SEED_MATCHES_WORLD.set(true);
        synchronized (FLAT_Y_HISTOGRAM) {
            FLAT_Y_HISTOGRAM.clear();
            flatYSamples = 0;
        }
        calibratedFlatTopY = Integer.MIN_VALUE;
        calibratedGrassTintRgb = 0x91BD59;
        flatWaitTicks = 0;
        LOGGED_NEAR.set(0);
        LOGGED_FAR.set(0);
        LOGGED_ERR.set(0);
    }

    public static void tick(Vec3 cameraPos) {
        if (!NativeVulkan.isLoaded()) {
            return;
        }
        final Minecraft mc = Minecraft.getInstance();
        final ClientLevel level = mc.level;
        if (level == null || cameraPos == null) {
            if (lastEnabled) {
                lastEnabled = false;
                NativeVulkan.configureOrionLod(false, 96, 63, -64, 320, 0, "");
                OrionVoxelLodEngine.reset();
            }
            return;
        }

        final boolean enabled = RTXSettingsConfig.isBuiltinLodEnabled()
                && !DhBridge.active()
                && !VoxyCompat.available();
        final int maxDistChunks = RTXSettingsConfig.getBuiltinLodDistanceChunks();
        final int quality = RTXSettingsConfig.getBuiltinLodQuality();
        final int neuralMode = RTXSettingsConfig.getBuiltinLodNeuralMode();

        final int dimKind = resolveDimKind(level);
        final int seaLevel = level.getSeaLevel();
        final int minY = level.getMinY();
        final int maxY = minY + level.getHeight(); // exclusive, including custom dimensions
        final String heightKey = dimKind == 0 && (minY != -64 || maxY != 320)
                ? "height_v1_" + minY + "_" + maxY : "";
        final String worldKey = buildWorldCacheKey(mc, level) + heightKey;

        if (enabled != lastEnabled || maxDistChunks != lastMaxDistChunks
                || quality != lastQuality || neuralMode != lastNeuralMode
                || !worldKey.equals(lastWorldKey)) {
            final boolean worldChanged = !worldKey.equals(lastWorldKey);
            // Workers can discard queued columns while disabled. Their scheduled keys
            // would otherwise prevent a same-world restart from filling those holes.
            if (enabled && !lastEnabled && !worldChanged) {
                GEN_EPOCH.incrementAndGet();
                NEAR_QUEUE.clear();
                FAR_QUEUE.clear();
                GEN_SCHEDULED_KEYS.clear();
            }
            lastEnabled = enabled;
            lastMaxDistChunks = maxDistChunks;
            lastQuality = quality;
            lastNeuralMode = neuralMode;
            lastWorldKey = worldKey;
            lastPlanChunkX = Integer.MIN_VALUE;
            lastPlanChunkZ = Integer.MIN_VALUE;
            planIncomplete = false;

            final String rootDir = resolveCacheDirectory(mc, level, worldKey);
            final String cacheDir = heightKey.isEmpty() || rootDir.isEmpty() || mc.getSingleplayerServer() == null
                    ? rootDir : Path.of(rootDir).resolve(heightKey).toString();
            System.out.println("[LOD-HEIGHT] range=[" + minY + "," + maxY + ") sections="
                    + level.getHeight() / 16 + " cache=" + cacheDir);
            NativeVulkan.configureOrionLod(enabled, maxDistChunks, seaLevel, minY, maxY, dimKind, cacheDir);
            NativeVulkan.setOrionLodQuality(quality);
            NativeVulkan.setOrionLodNeuralMode(neuralMode);
            final Path cachePath = cacheDir.isEmpty() ? null : Path.of(cacheDir);
            OrionLodQuadCache.setCacheRoot(cachePath);
            OrionLodBrickCache.setCacheRoot(cachePath);
            OrionVoxelLodEngine.reset();

            if (worldChanged) {
                WORLD_EPOCH.incrementAndGet();
                final GenContext old = currentGenContext;
                currentGenContext = null;
                if (old != null && old.directMcaReader != null) {
                    old.directMcaReader.close();
                }
                resetPlannerState();
            }
        }

        if (!enabled) {
            return;
        }

        // 确保资源包方块图集已就绪并上传至 Vulkan（供 orion_lod.frag 使用）
        if (!OrionLodBlockAtlas.isReady()) {
            return;
        }
        OrionLodBlockAtlas.ensureUploadedToNative();
        final int curAtlasGen = OrionLodBlockAtlas.getAtlasGeneration();
        if (curAtlasGen != lastAtlasGeneration) {
            final OrionLodBlockAtlas.BlockVisual grassVis = OrionLodBlockAtlas.resolve("minecraft:grass_block");
            NativeVulkan.setOrionLodGrassTiles(grassVis.topTile(), grassVis.sideTile());
        }
        if (lastAtlasGeneration != -1 && curAtlasGen != lastAtlasGeneration) {
            System.out.println("[ORION-LOD] Block atlas reloaded (gen " + curAtlasGen + "), rebuilding LOD columns");
            LIVE_CHUNKS.clear();
            MCA_CHUNKS.clear();
            OrionLodQuadCache.clearMemoryCache();
            OrionLodBrickCache.clearMemoryCache();
            GEN_EPOCH.incrementAndGet();
            NativeVulkan.clearOrionLod();
            resetPlannerState();
        }
        lastAtlasGeneration = curAtlasGen;

        final int vanillaRd = Math.max(4, mc.options.getEffectiveRenderDistance());
        NativeVulkan.updateOrionLodCamera(cameraPos.x, cameraPos.y, cameraPos.z, vanillaRd);

        frameCounter++;
        if (frameCounter % 300L == 0) OrionLodVertical.report(false);
        if ((frameCounter % 10L) == 0L) {
            final long[] evicted = NativeVulkan.drainEvictedOrionLodKeys();
            if (evicted != null && evicted.length > 0) {
                for (long ek : evicted) {
                    GEN_SCHEDULED_KEYS.remove(ek);
                }
                planIncomplete = true;
            }
        }

        // 轻量捕获实时区块 3D 快照（<= 300 us）+ 校验超平坦地面高度
        if ((frameCounter % 20L) == 1L) {
            enqueueNearbyLoadedChunks(level, cameraPos, vanillaRd);
        }
        captureLiveChunks(level, cameraPos, vanillaRd, dimKind);

        // 确保单人上下文与后台线程就绪，按 LOD 排程
        ensureGenWorkersStarted();
        ensureSingleplayerGenContext(mc, level, dimKind, seaLevel, minY, level.getHeight());

        final GenContext gctx = currentGenContext;
        if (gctx != null && gctx.isFlat && gctx.heightAccessor.getHeight() <= 1024 && calibratedFlatTopY <= -32000 && flatWaitTicks < 12) {
            flatWaitTicks++;
        } else {
            scheduleColumnsIfNeeded(level, cameraPos, maxDistChunks, vanillaRd, quality);
        }
    }

    private static void enqueueNearbyLoadedChunks(ClientLevel level, Vec3 cam, int vanillaRd) {
        if (PENDING_LIVE_SET.size() >= MAX_PENDING_REAL_CHUNKS) {
            return;
        }
        final int camCx = ((int) Math.floor(cam.x)) >> 4;
        final int camCz = ((int) Math.floor(cam.z)) >> 4;
        final int r = Math.min(vanillaRd, 16);
        final ClientChunkCache cache = level.getChunkSource();
        int added = 0;

        for (int dz = -r; dz <= r && added < 16; dz++) {
            for (int dx = -r; dx <= r && added < 16; dx++) {
                final int cx = camCx + dx;
                final int cz = camCz + dz;
                final long key = ChunkPos.pack(cx, cz);
                if (LIVE_CHUNKS.containsKey(key) || PENDING_LIVE_SET.contains(key)) {
                    continue;
                }
                if (cache.getChunk(cx, cz, ChunkStatus.FULL, false) != null && PENDING_LIVE_SET.add(key)) {
                    PENDING_LIVE_CHUNKS.offer(key);
                    added++;
                }
            }
        }
    }

    private static void captureLiveChunks(ClientLevel level, Vec3 cam, int vanillaRd, int dimKind) {
        if (LIVE_CHUNKS.size() > MAX_LIVE_CHUNKS && cam != null) {
            final int camCx = ((int) Math.floor(cam.x)) >> 4;
            final int camCz = ((int) Math.floor(cam.z)) >> 4;
            final int keepR = vanillaRd + 14;
            LIVE_CHUNKS.keySet().removeIf(
                    k -> Math.max(Math.abs(ChunkPos.getX(k) - camCx), Math.abs(ChunkPos.getZ(k) - camCz)) > keepR);
        }

        final ClientChunkCache cache = level.getChunkSource();
        final long startNs = System.nanoTime();
        int done = 0;

        while (done < MAX_LIVE_CAPTURE_PER_FRAME) {
            if (done > 0 && (System.nanoTime() - startNs) >= MAX_CAPTURE_NS_PER_FRAME) {
                break;
            }
            final Long boxed = PENDING_LIVE_CHUNKS.poll();
            if (boxed == null) {
                break;
            }
            final long cKey = boxed;
            PENDING_LIVE_SET.remove(cKey);
            final int cx = ChunkPos.getX(cKey);
            final int cz = ChunkPos.getZ(cKey);
            final LevelChunk lc = cache.getChunk(cx, cz, ChunkStatus.FULL, false);
            if (lc == null) {
                continue;
            }

            final OrionVoxelLodMesher.Chunk3DData data = OrionVoxelLodMesher.captureLiveChunk(lc, dimKind);
            if (data != null) {
                LIVE_CHUNKS.put(cKey, data);
                MCA_CHUNKS.remove(cKey);
                calibratedGrassTintRgb = data.grassRgb;
                sampleFlatCalibrationAndSeedProbe(lc, data);
            }
            done++;
        }
    }

    private static void sampleFlatCalibrationAndSeedProbe(LevelChunk lc, OrionVoxelLodMesher.Chunk3DData data) {
        final GenContext flatCtx = currentGenContext;
        if (flatCtx != null && flatCtx.isFlat && flatCtx.heightAccessor.getHeight() <= 1024 && flatYSamples < 4096) {
            final int[] sx = { 2, 13, 2, 13, 8 };
            final int[] sz = { 2, 2, 13, 13, 8 };
            for (int p = 0; p < 5; p++) {
                final int gTop = lc.getHeight(Heightmap.Types.WORLD_SURFACE, sx[p], sz[p]) + 1;
                if (gTop > lc.getMinY()) {
                    synchronized (FLAT_Y_HISTOGRAM) {
                        FLAT_Y_HISTOGRAM.merge(gTop, 1, Integer::sum);
                        flatYSamples++;
                        if (flatYSamples >= 16 && (flatYSamples & 15) == 0) {
                            int modeY = Integer.MIN_VALUE;
                            int bestCnt = 0;
                            for (var e : FLAT_Y_HISTOGRAM.entrySet()) {
                                if (e.getValue() > bestCnt) {
                                    bestCnt = e.getValue();
                                    modeY = e.getKey();
                                }
                            }
                            if (modeY > -32000 && (calibratedFlatTopY == Integer.MIN_VALUE
                                    || Math.abs(modeY - calibratedFlatTopY) >= 2)) {
                                calibratedFlatTopY = modeY;
                                if (Math.abs(modeY - flatCtx.flatTopY) >= 2) {
                                    GEN_EPOCH.incrementAndGet();
                                    NEAR_QUEUE.clear();
                                    FAR_QUEUE.clear();
                                    GEN_SCHEDULED_KEYS.clear();
                                    lastPlanChunkX = Integer.MIN_VALUE;
                                    lastPlanChunkZ = Integer.MIN_VALUE;
                                    planIncomplete = false;
                                    if (NativeVulkan.isLoaded()) {
                                        NativeVulkan.clearOrionLod();
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        if (SEED_CHECK_SAMPLES.get() < 16 && ((lc.getPos().x() + lc.getPos().z()) & 3) == 0
                && SEED_VERIFY_QUEUE.size() < 32) {
            final int hm = lc.getHeight(Heightmap.Types.WORLD_SURFACE, 8, 8);
            if (hm > lc.getMinY()) {
                SEED_VERIFY_QUEUE.offer(new SeedProbe(WORLD_EPOCH.get(),
                        lc.getPos().getMinBlockX() + 8, lc.getPos().getMinBlockZ() + 8, hm));
            }
        }
    }

    private static void ensureSingleplayerGenContext(
            Minecraft mc, ClientLevel clientLevel,
            int dimKind, int seaLevel, int minY, int height) {
        final long epoch = WORLD_EPOCH.get();
        final GenContext existing = currentGenContext;
        if (existing != null && existing.epoch == epoch) {
            return;
        }
        final IntegratedServer server = mc.getSingleplayerServer();
        if (server == null) {
            return;
        }
        try {
            final ResourceKey<Level> dimKey = clientLevel.dimension();
            final ServerLevel serverLevel = server.getLevel(dimKey);
            if (serverLevel == null) {
                return;
            }
            final ChunkGenerator generator = serverLevel.getChunkSource().getGenerator();
            final ChunkMap chunkMap = serverLevel.getChunkSource().chunkMap;
            final RandomState randomState = serverLevel.getChunkSource().randomState();
            final BiomeResolver resolver = generator.getBiomeSource().createCachingResolver(randomState);
            final LevelHeightAccessor heightAccessor = LevelHeightAccessor.create(minY, height);
            final int effectiveSeaLevel = generator.getSeaLevel();

            boolean isFlat = false;
            int flatTopY = -32768;
            int flatTopRgb = 0x72B44E;
            int flatMatId = OrionLodBlockAtlas.MAT_OPAQUE;

            if (generator instanceof FlatLevelSource flatSource) {
                isFlat = true;
                var layers = flatSource.settings().getLayers();
                Holder<Biome> flatBiome = flatSource.settings().getBiome();
                int topIdx = -1;
                BlockState topState = null;
                for (int yIdx = layers.size() - 1; yIdx >= 0; yIdx--) {
                    BlockState bs = layers.get(yIdx);
                    if (bs != null && !bs.isAir()) {
                        topState = bs;
                        topIdx = yIdx;
                        break;
                    }
                }
                if (topState != null) {
                    int[] tmpMat = new int[1];
                    flatTopY = minY + topIdx + 1;
                    flatTopRgb = OrionLodColorPalette.resolveRealBlockColor(topState, flatBiome, 0, 0, tmpMat);
                    flatMatId = (tmpMat[0] == OrionLodColorPalette.MAT_WATER)
                            ? OrionLodBlockAtlas.MAT_WATER
                            : OrionLodBlockAtlas.MAT_OPAQUE;
                }
            }

            final PalettedContainerFactory palFactory = PalettedContainerFactory.create(serverLevel.registryAccess());
            final OrionDirectMcaReader directMcaReader = new OrionDirectMcaReader(serverLevel);

            currentGenContext = new GenContext(
                    epoch, serverLevel, generator, chunkMap, randomState, resolver, heightAccessor,
                    palFactory, directMcaReader,
                    effectiveSeaLevel, dimKind, isFlat, flatTopY, flatTopRgb, flatMatId);
        } catch (Throwable t) {
            currentGenContext = null;
        }
    }

    private static void scheduleColumnsIfNeeded(ClientLevel level, Vec3 cam, int maxDistChunks, int vanillaRd, int quality) {
        final GenContext ctx = currentGenContext;
        if (ctx == null || ctx.epoch != WORLD_EPOCH.get()) {
            return;
        }
        final int curCx = ((int) Math.floor(cam.x)) >> 4;
        final int curCz = ((int) Math.floor(cam.z)) >> 4;
        final long genEpoch = GEN_EPOCH.get();
        // 世界、图集、LOD 设置变更会重置 lastPlanChunkX/Z；驱逐回报会置 planIncomplete。
        // 队列被消费不会删除 GEN_SCHEDULED_KEYS，静止时无需再遍历所有列或锁两条队列。
        final boolean complete = !planIncomplete && lastPlanChunkX != Integer.MIN_VALUE
                && lastPlanChunkZ != Integer.MIN_VALUE && genEpoch == lastPlanGenEpoch
                && vanillaRd == lastPlanVanillaRd;
        if (complete && cam.x == lastPlanX && cam.z == lastPlanZ) {
            return;
        }
        final boolean moved = Math.abs(curCx - lastPlanChunkX) >= 2 || Math.abs(curCz - lastPlanChunkZ) >= 2;
        final int totalQueued = NEAR_QUEUE.size() + FAR_QUEUE.size();
        if (!moved && !(planIncomplete && totalQueued < 256) && totalQueued > 32) {
            return;
        }
        lastPlanChunkX = curCx;
        lastPlanChunkZ = curCz;

        final double maxBlocks = maxDistChunks * 16.0;
        final double vanillaBlocks = Math.max(4, vanillaRd) * 16.0;
        // A horizontal radius cannot prove vertical coverage below a flying camera.

        final boolean prune = GEN_SCHEDULED_KEYS.size() > 16384;
        if (prune) {
            GEN_SCHEDULED_KEYS.removeIf(k -> {
                final int kLod = unpackColLod(k);
                final int kColBlocks = 32 * XZ_STEP[kLod];
                final double kRingMax = ringMaxForLod(kLod, maxBlocks, quality, vanillaBlocks);
                final double kCx = (unpackColX(k) + 0.5) * kColBlocks;
                final double kCz = (unpackColZ(k) + 0.5) * kColBlocks;
                final double limit = kRingMax + 2.5 * kColBlocks;
                final double ddx = kCx - cam.x;
                final double ddz = kCz - cam.z;
                return (ddx * ddx + ddz * ddz) > (limit * limit);
            });
        }

        // Both the centre distance and the farthest corner distance can change
        // by at most the camera displacement. Only revisit the boundary bands.
        // A small guard keeps exact boundary cases on the original path.
        final double travel = complete && !prune
                ? Math.hypot(cam.x - lastPlanX, cam.z - lastPlanZ) + 1.0e-5
                : Double.POSITIVE_INFINITY;
        planIncomplete = false;

        // 远景通道 (L2 -> L3 -> L4 目标环带，近距优先) 与近中景通道 (L0/L1 分级优先：内圈 L1 封边 -> L0 1m 真方块 -> 外圈 L1)
        final double innerL1Radius = vanillaBlocks + 192.0;
        final double innerL1RadiusSq = innerL1Radius * innerL1Radius;
        final int[] lodOrder = { 2, 3, 4, 5, 6, 0, 1 };
        for (int lod : lodOrder) {
            if ((lod == 5 && maxBlocks <= 4096) || (lod == 6 && maxBlocks <= 8192)) continue;
            final PriorityBlockingQueue<ColTask> dstQueue = (lod <= 1) ? NEAR_QUEUE : FAR_QUEUE;
            // 仅渲染线程入队，工作线程只会取走或清空任务。可用槽位因此是保守下界，
            // 用尽时再加锁读取队列长度，避免对每个候选列调用 PriorityBlockingQueue.size()。
            int freeSlots = MAX_PENDING_COLUMNS_PER_LANE - dstQueue.size();
            if (freeSlots <= 0) {
                planIncomplete = true;
                continue;
            }
            final int colBlocks = 32 * XZ_STEP[lod];
            final double ringMin = ringMinForLod(lod, quality, vanillaBlocks);
            final double ringMax = ringMaxForLod(lod, maxBlocks, quality, vanillaBlocks);
            if (ringMin > maxBlocks + colBlocks) {
                continue;
            }

            final int camColX = Math.floorDiv((int) Math.floor(cam.x), colBlocks);
            final int camColZ = Math.floorDiv((int) Math.floor(cam.z), colBlocks);
            final int colR = Math.max(1, (int) Math.ceil((ringMax + colBlocks) / colBlocks));
            final double coveredOuter = ringMax + colBlocks - travel;
            final double coveredOuterSq = coveredOuter > 0.0 ? coveredOuter * coveredOuter : -1.0;
            final double coveredInner = (lod <= 1 ? 0.0 : ringMin) + travel;
            final double coveredInnerSq = coveredInner * coveredInner;

            scanColumns:
            for (int dz = -colR; dz <= colR; dz++) {
                for (int dx = -colR; dx <= colR; dx++) {
                    final int colX = camColX + dx;
                    final int colZ = camColZ + dz;
                    final double minX = (double) colX * colBlocks;
                    final double minZ = (double) colZ * colBlocks;
                    final double maxX = minX + colBlocks;
                    final double maxZ = minZ + colBlocks;

                    final double farDx = Math.max(Math.abs(minX - cam.x), Math.abs(maxX - cam.x));
                    final double farDz = Math.max(Math.abs(minZ - cam.z), Math.abs(maxZ - cam.z));
                    final double farDistSq = farDx * farDx + farDz * farDz;

                    if (lod >= 2 && ringMin > 0.0 && farDistSq < ringMin * ringMin) {
                        continue;
                    }

                    final double cx = 0.5 * (minX + maxX);
                    final double cz = 0.5 * (minZ + maxZ);
                    final double dSq = (cx - cam.x) * (cx - cam.x) + (cz - cam.z) * (cz - cam.z);
                    if (dSq > (ringMax + colBlocks) * (ringMax + colBlocks)) {
                        continue;
                    }
                    if (dSq <= coveredOuterSq && farDistSq >= coveredInnerSq) {
                        continue;
                    }
                    final double sortDistSq;
                    if (lod == 0) {
                        final double pCx = (Math.floorDiv(colX, 2) + 0.5) * 64.0;
                        final double pCz = (Math.floorDiv(colZ, 2) + 0.5) * 64.0;
                        sortDistSq = (pCx - cam.x) * (pCx - cam.x) + (pCz - cam.z) * (pCz - cam.z);
                    } else {
                        sortDistSq = dSq;
                    }
                    final int priorityTier;
                    if (lod == 1) {
                        priorityTier = (dSq <= innerL1RadiusSq) ? 0 : 2;
                    } else if (lod == 0) {
                        priorityTier = 1;
                    } else {
                        priorityTier = 0;
                    }
                    final long packedKey = packColKey(lod, colX, colZ);
                    if (GEN_SCHEDULED_KEYS.add(packedKey)) {
                        dstQueue.offer(new ColTask(ctx.epoch, genEpoch, lod, colX, colZ, priorityTier, sortDistSq, dSq, ctx));
                        if (--freeSlots == 0) {
                            freeSlots = MAX_PENDING_COLUMNS_PER_LANE - dstQueue.size();
                            if (freeSlots <= 0) {
                                planIncomplete = true;
                                break scanColumns;
                            }
                        }
                    }
                }
            }
        }
        lastPlanX = cam.x;
        lastPlanZ = cam.z;
        lastPlanVanillaRd = vanillaRd;
        lastPlanGenEpoch = genEpoch;
    }

    private static final double[] DH_UNIT_BLOCKS = { 64.0, 128.0, 192.0, 256.0, 320.0 };
    private static final double[] DH_QUAD_BASE   = { 2.0,  2.0,   2.0,   2.2,   2.2   };

    private static double ringBoundaryForLod(int lod, int quality, double vanillaBlocks) {
        final int q = Math.max(0, Math.min(4, quality));
        final double effUnit = Math.max(DH_UNIT_BLOCKS[q], vanillaBlocks + 32.0);
        final double base = DH_QUAD_BASE[q];
        final double r0 = Math.min(effUnit * base, vanillaBlocks + 192.0);
        if (lod == 0) return r0;
        final double r1 = Math.min(r0 * base, vanillaBlocks + 512.0);
        if (lod == 1) return r1;
        final double r2 = Math.max(r1 * base, vanillaBlocks + 1280.0);
        if (lod == 2) return r2;
        return Math.max(r2 * base, vanillaBlocks + 2560.0);
    }

    private static double ringMinForLod(int lod, int quality, double vanillaBlocks) {
        if (lod == 6) return L6_START;
        if (lod == 5) return L5_START;
        if (lod <= 1) {
            return 0.0;
        }
        final double colBlocks = 32.0 * XZ_STEP[lod];
        final double prevBoundary = ringBoundaryForLod(lod - 2, quality, vanillaBlocks);
        return Math.max(0.0, prevBoundary - 2.0 * colBlocks);
    }

    private static double ringMaxForLod(int lod, double maxBlocks, int quality, double vanillaBlocks) {
        // A child centre is at most 0.708 child widths from its parent centre.
        // The scheduler adds one child width beyond each split for handover.
        if (lod == 4) return Math.min(maxBlocks, L5_START);
        if (lod == 5) return Math.min(maxBlocks, L6_START);
        if (lod == 6) {
            return maxBlocks;
        }
        final double dhBoundary = ringBoundaryForLod(lod, quality, vanillaBlocks);
        final double parentColBlocks = 64.0 * XZ_STEP[lod];
        return Math.min(maxBlocks, dhBoundary + parentColBlocks);
    }

    private static void ensureGenWorkersStarted() {
        if (workersStarted) {
            return;
        }
        synchronized (OrionLodManager.class) {
            if (workersStarted) {
                return;
            }
            workersStarted = true;
            final int cores = Math.max(2, Runtime.getRuntime().availableProcessors());
            final int nearThreads = Math.max(2, Math.min(4, cores / 2));
            final int farThreads = Math.max(2, Math.min(3, cores / 3));
            for (int i = 0; i < nearThreads; i++) {
                Thread nearThread = new Thread(() -> genWorkerLoop(NEAR_QUEUE, true), "Orion-LOD-Near-" + i);
                nearThread.setDaemon(true);
                nearThread.setPriority(Thread.MIN_PRIORITY);
                nearThread.start();
            }
            for (int i = 0; i < farThreads; i++) {
                Thread farThread = new Thread(() -> genWorkerLoop(FAR_QUEUE, false), "Orion-LOD-Far-" + i);
                farThread.setDaemon(true);
                farThread.setPriority(Thread.MIN_PRIORITY);
                farThread.start();
            }
        }
    }

    private static void drainSeedVerifyQueue(GenContext ctx) {
        if (ctx.isFlat || ctx.dimKind != 0) {
            SEED_VERIFY_QUEUE.clear();
            return;
        }
        SeedProbe probe;
        while ((probe = SEED_VERIFY_QUEUE.poll()) != null) {
            if (probe.epoch != WORLD_EPOCH.get()) {
                continue;
            }
            int surfY = ctx.generator.getBaseHeight(
                    probe.wx, probe.wz, Heightmap.Types.WORLD_SURFACE_WG,
                    ctx.heightAccessor, ctx.randomState);
            long diff = Math.abs((long) probe.realTopY - (long) surfY);
            int count = SEED_CHECK_SAMPLES.incrementAndGet();
            long totalErr = SEED_CHECK_ERROR_SUM.addAndGet(diff);
            if (count >= 8 && (totalErr / count) > 22L) {
                if (SEED_MATCHES_WORLD.compareAndSet(true, false)) {
                    GEN_EPOCH.incrementAndGet();
                    NEAR_QUEUE.clear();
                    FAR_QUEUE.clear();
                    GEN_SCHEDULED_KEYS.clear();
                    lastPlanChunkX = Integer.MIN_VALUE;
                    lastPlanChunkZ = Integer.MIN_VALUE;
                    if (NativeVulkan.isLoaded()) {
                        NativeVulkan.clearOrionLod();
                    }
                }
            }
        }
    }

    private static void genWorkerLoop(PriorityBlockingQueue<ColTask> queue, boolean isNear) {
        final OrionVoxelLodMesher.MesherScratch mesherScratch = new OrionVoxelLodMesher.MesherScratch();
        final byte[] colScratch = new byte[16];
        final ByteBuffer colBuf = ByteBuffer.wrap(colScratch).order(ByteOrder.LITTLE_ENDIAN);
        final int[] topY = new int[1024];
        final int[] tileId = new int[1024];
        final int[] rgb = new int[1024];
        final byte[] matId = new byte[1024];
        final byte[] wd = new byte[1024];
        final int[] sideTile = new int[1024];
        final int[] sideRgb = new int[1024];
        final OrionLodBrickBuilder.Collector surfaceBrickCollector = new OrionLodBrickBuilder.Collector();
        mesherScratch.buildBricks = BRICK_RT_ENABLED;
        mesherScratch.skipQuads = BRICK_RT_PURE_MODE;

        int ops = 0;
        while (true) {
            try {
                if (!OrionLodBlockAtlas.isReady()) {
                    Thread.sleep(50L);
                    continue;
                }
                if (NativeVulkan.isLoaded() && NativeVulkan.getOrionLodPendingCount() >= 1536) {
                    Thread.sleep(10L);
                    continue;
                }
                ColTask polled = queue.poll();
                if (polled == null && isNear) {
                    polled = FAR_QUEUE.poll();
                }
                if (polled == null) {
                    polled = queue.poll(150L, TimeUnit.MILLISECONDS);
                    if (polled == null) {
                        if (BRICK_RT_PURE_MODE) {
                            OrionLodBrickCache.flushOneDirty();
                        } else {
                            OrionLodQuadCache.flushOneDirty();
                        }
                        continue;
                    }
                }
                final ColTask task = polled;
                if (!OrionLodBlockAtlas.isReady()) {
                    Thread.sleep(50L);
                    continue;
                }
                if (task.epoch != WORLD_EPOCH.get() || task.genEpoch != GEN_EPOCH.get()
                        || !RTXSettingsConfig.isBuiltinLodEnabled() || DhBridge.active() || VoxyCompat.available()) {
                    continue;
                }
                final GenContext ctx = task.ctx;
                drainSeedVerifyQueue(ctx);

                if (MCA_CHUNKS.size() > MAX_MCA_CHUNKS) {
                    int toRemove = MCA_CHUNKS.size() - (MAX_MCA_CHUNKS / 2);
                    for (Long k : MCA_CHUNKS.keySet()) {
                        if (toRemove-- <= 0)
                            break;
                        MCA_CHUNKS.remove(k);
                    }
                }

                final BooleanSupplier isCancelled = () -> task.epoch != WORLD_EPOCH.get()
                        || task.genEpoch != GEN_EPOCH.get()
                        || !RTXSettingsConfig.isBuiltinLodEnabled() || DhBridge.active() || VoxyCompat.available();

                OrionVoxelLodMesher.ColumnQuadMesh mesh = BRICK_RT_ENABLED
                        ? null
                        : OrionLodQuadCache.get(task.lod, task.colX, task.colZ);
                OrionLodBrickBuilder.ColumnBricks bricks = BRICK_RT_PURE_MODE
                        ? OrionLodBrickCache.get(task.lod, task.colX, task.colZ)
                        : null;
                boolean fromCache = BRICK_RT_PURE_MODE
                        ? (bricks != null && !bricks.isEmpty())
                        : (mesh != null);

                OrionLodVertical vertical = null;
                if (!fromCache) {
                    final int xzStep = XZ_STEP[task.lod];
                    final int yStep = Y_STEP[task.lod];
                    final int effFlatTopY = (calibratedFlatTopY > -32000) ? calibratedFlatTopY : ctx.flatTopY;

                    if (task.lod <= 1) {
                        // L0/L1: 真 3D 贪心合并体素网格
                        final int chunksPerSide = 2 * xzStep; // 2 or 4
                        final int baseCx = task.colX * chunksPerSide;
                        final int baseCz = task.colZ * chunksPerSide;
                        final OrionVoxelLodMesher.Chunk3DData[] chunks = new OrionVoxelLodMesher.Chunk3DData[chunksPerSide
                                * chunksPerSide];
                        boolean missingAny = false;
                        final int effFlatRgb = calibratedGrassTintRgb;
                        for (int czr = 0; czr < chunksPerSide; czr++) {
                            for (int cxr = 0; cxr < chunksPerSide; cxr++) {
                                if (isCancelled.getAsBoolean())
                                    break;
                                OrionVoxelLodMesher.Chunk3DData c = getOrDecode3DChunkDirect(
                                        ctx.directMcaReader, baseCx + cxr, baseCz + czr, ctx.dimKind, effFlatRgb);
                                chunks[czr * chunksPerSide + cxr] = c;
                                if (c == null)
                                    missingAny = true;
                            }
                        }
                        if (isCancelled.getAsBoolean()) {
                            continue;
                        }

                        int[] fallbackSurf = null;
                        OrionLodBlockAtlas.BlockVisual[] fallbackSurfVis = null;
                        int[] fallbackTrunkTopY = null;
                        OrionLodBlockAtlas.BlockVisual[] fallbackTrunkVis = null;
                        int[] fallbackCanopyMinY = null;
                        int[] fallbackCanopyMaxY = null;
                        OrionLodBlockAtlas.BlockVisual[] fallbackCanopyVis = null;
                        int[] fallbackGrassRgb = null;
                        int[] fallbackFoliageRgb = null;
                        int[] fallbackWaterRgb = null;
                        int[] tintOut = new int[] { effFlatRgb, 0x59AE30, 0x3F76E4 };

                        if (missingAny && !ctx.isFlat && SEED_MATCHES_WORLD.get()) {
                            if (task.lod == 0) {
                                // L0 离线 ProtoChunk + FEATURES 真树真地形生成（仿 DH 3.3.2）
                                OrionVoxelLodMesher.Chunk3DData[] gen = OrionOfflineWorldGen.generateL0Column2x2(
                                        ctx.serverLevel, ctx.generator, ctx.randomState, ctx.palFactory,
                                        baseCx, baseCz, ctx.dimKind, chunks, isCancelled);
                                if (isCancelled.getAsBoolean()) {
                                    continue;
                                }
                                for (int czr = 0; czr < 2; czr++) {
                                    for (int cxr = 0; cxr < 2; cxr++) {
                                        final int idx2 = czr * 2 + cxr;
                                        if (chunks[idx2] == null && gen[idx2] != null) {
                                            chunks[idx2] = gen[idx2];
                                            MCA_CHUNKS.putIfAbsent(ChunkPos.pack(baseCx + cxr, baseCz + czr),
                                                    gen[idx2]);
                                        }
                                    }
                                }
                            } else {
                                // L1 快速 17×17 插值地形 + 带木干与悬挑圆冠的真形态树
                                fallbackSurf = new int[1024];
                                Arrays.fill(fallbackSurf, -32768);
                                fallbackSurfVis = new OrionLodBlockAtlas.BlockVisual[1024];
                                fallbackTrunkTopY = new int[1024];
                                Arrays.fill(fallbackTrunkTopY, -32768);
                                fallbackTrunkVis = new OrionLodBlockAtlas.BlockVisual[1024];
                                fallbackCanopyMinY = new int[1024];
                                Arrays.fill(fallbackCanopyMinY, 32767);
                                fallbackCanopyMaxY = new int[1024];
                                Arrays.fill(fallbackCanopyMaxY, -32768);
                                fallbackCanopyVis = new OrionLodBlockAtlas.BlockVisual[1024];
                                fallbackGrassRgb = new int[1024];
                                fallbackFoliageRgb = new int[1024];
                                fallbackWaterRgb = new int[1024];
                                OrionOfflineWorldGen.populateFastProceduralL1SurfaceAndTrees(
                                        ctx.generator, ctx.randomState, ctx.biomeResolver, ctx.heightAccessor,
                                        ctx.seaLevel, ctx.dimKind,
                                        task.colX * 32 * xzStep, task.colZ * 32 * xzStep, xzStep,
                                        chunks, chunksPerSide,
                                        fallbackSurf, fallbackSurfVis,
                                        fallbackTrunkTopY, fallbackTrunkVis,
                                        fallbackCanopyMinY, fallbackCanopyMaxY, fallbackCanopyVis,
                                        tintOut, fallbackGrassRgb, fallbackFoliageRgb, fallbackWaterRgb, isCancelled);
                                if (isCancelled.getAsBoolean()) {
                                    continue;
                                }
                            }
                        }

                        mesherScratch.foundationHalo = null;
                        if (ctx.isFlat && ctx.heightAccessor.getHeight() > 1024) {
                            // A flat generator can back a hand-built mountain city.
                            // Cull only buried rock, preserving cliffs across column seams.
                            int stride = chunksPerSide + 2;
                            int floor = ctx.heightAccessor.getMinY();
                            int[] halo = new int[stride * stride];
                            for (int z = -1; z <= chunksPerSide; z++) {
                                for (int x = -1; x <= chunksPerSide; x++) {
                                    boolean outX = x < 0 || x >= chunksPerSide;
                                    boolean outZ = z < 0 || z >= chunksPerSide;
                                    if (outX && outZ) continue;
                                    var src = outX || outZ
                                            ? getOrDecode3DChunkDirect(ctx.directMcaReader,
                                                    baseCx + x, baseCz + z, ctx.dimKind, effFlatRgb)
                                            : chunks[z * chunksPerSide + x];
                                    halo[(z + 1) * stride + x + 1] = src == null ? floor : src.foundationTop(floor);
                                }
                            }
                            mesherScratch.foundationHalo = halo;
                        }
                        mesh = OrionVoxelLodMesher.mesh3DColumnQuads(
                                ctx.dimKind, ctx.seaLevel, xzStep, yStep, chunks, chunksPerSide,
                                ctx.isFlat, effFlatTopY, effFlatRgb, ctx.flatMatId,
                                fallbackSurf, fallbackSurfVis,
                                fallbackTrunkTopY, fallbackTrunkVis,
                                fallbackCanopyMinY, fallbackCanopyMaxY, fallbackCanopyVis,
                                tintOut[0], tintOut[1], tintOut[2],
                                fallbackGrassRgb, fallbackFoliageRgb, fallbackWaterRgb, mesherScratch);
                        if (BRICK_RT_ENABLED) {
                            bricks = mesherScratch.brickCollector.finish();
                        }
                    } else {
                        // L2–L6 (cellStride=1 -> 32x32，4/8/16/32/64m)：高精度平滑远山网格
                        final int cellStride = 1;
                        // Shared references only for this build. Never retain decoded regions in the brick cache.
                        var sources = new OrionMcaChunkDecoder.DecodedChunk[1024];
                        int[] night = new int[1024];
                        vertical = new OrionLodVertical(ctx.heightAccessor.getMinY());
                        mesh = buildSurfaceColumnMesh(
                                ctx, task.lod, task.colX, task.colZ, effFlatTopY, cellStride,
                                colScratch, colBuf, topY, tileId, rgb, matId, wd, sideTile, sideRgb, sources, night,
                                vertical, BRICK_RT_PURE_MODE, isCancelled);
                        if (BRICK_RT_ENABLED && mesh != null && !isCancelled.getAsBoolean()) {
                            bricks = surfaceBrickCollector.buildFromSurfaceGrid(
                                    xzStep, topY, tileId, rgb, matId, wd, sideTile, sideRgb, sources, night, vertical);
                        }
                    }

                    if (isCancelled.getAsBoolean()) {
                        continue;
                    }
                    if (BRICK_RT_PURE_MODE && bricks != null && !bricks.isEmpty()) {
                        OrionLodBrickCache.put(task.lod, task.colX, task.colZ, bricks);
                    } else if (!BRICK_RT_PURE_MODE && mesh != null && mesh.sliceTys().length > 0) {
                        OrionLodQuadCache.put(task.lod, task.colX, task.colZ, mesh);
                    }
                }

                final boolean hasQuads = !BRICK_RT_PURE_MODE && mesh != null && mesh.sliceTys().length > 0;
                final boolean hasBricks = bricks != null && !bricks.isEmpty();
                if ((hasQuads || hasBricks)
                        && task.epoch == WORLD_EPOCH.get()
                        && task.genEpoch == GEN_EPOCH.get() && NativeVulkan.isLoaded()) {
                    if (hasQuads) {
                        NativeVulkan.submitOrionLodColumnQuads(
                                task.lod, task.colX, task.colZ,
                                mesh.sliceTys(), mesh.opaqueCounts(), mesh.waterCounts(),
                                mesh.quadBytes());
                    }
                    if (hasBricks) {
                        if (task.lod >= 2) OrionLodVertical.record(task.lod, vertical);
                        NativeVulkan.submitOrionLodColumnBricks(
                                task.lod, task.colX, task.colZ,
                                bricks.metaBytes(), bricks.maskBytes(), bricks.voxelMats());
                    }
                    final boolean taskIsNear = (task.lod <= 1);
                    final int logged = taskIsNear ? LOGGED_NEAR.incrementAndGet() : LOGGED_FAR.incrementAndGet();
                    if (logged <= 5) {
                        System.out.println("[ORION-LOD] Phase2.5 " + (taskIsNear ? "Near" : "Far")
                                + " lod=" + task.lod + " (" + task.colX + "," + task.colZ + ")"
                                + " bricks=" + (bricks != null ? bricks.brickCount() : 0)
                                + (hasQuads ? (" quads=" + (mesh.quadBytes().length / 8)) : " [pure-brick]")
                                + (fromCache ? " [disk-cache]" : " [built]"));
                    }
                }

                if ((++ops & 7) == 0) {
                    if (BRICK_RT_PURE_MODE) {
                        OrionLodBrickCache.flushOneDirty();
                    } else {
                        OrionLodQuadCache.flushOneDirty();
                    }
                }
            } catch (InterruptedException ie) {
                Thread.currentThread().interrupt();
                return;
            } catch (Throwable t) {
                if (LOGGED_ERR.incrementAndGet() <= 8) {
                    System.err.println("[ORION-LOD] worker error: " + t);
                    t.printStackTrace(System.err);
                }
            }
        }
    }

    private static OrionVoxelLodMesher.ColumnQuadMesh buildSurfaceColumnMesh(
            GenContext ctx, int lod, int colX, int colZ, int effFlatTopY, int cellStride,
            byte[] colScratch, ByteBuffer colBuf,
            int[] topY, int[] tileId, int[] rgb, byte[] matId, byte[] wdArr,
            int[] sideTile, int[] sideRgb, OrionMcaChunkDecoder.DecodedChunk[] sources, int[] night,
            OrionLodVertical vertical, boolean skipQuads, BooleanSupplier isCancelled) throws InterruptedException {
        final int xzStep = XZ_STEP[lod];
        final int yStep = Y_STEP[lod];
        final int gridDim = 32 / cellStride;
        final int sampleStep = xzStep * cellStride;
        final int baseX = colX * 32 * xzStep;
        final int baseZ = colZ * 32 * xzStep;
        final int quarterSampleY = ctx.dimKind == 1 ? 16 : 20;
        final boolean allowProc = !ctx.isFlat && SEED_MATCHES_WORLD.get();
        final boolean flatValid = ctx.isFlat && effFlatTopY > -32000;

        final int grassTile = OrionLodBlockAtlas.resolve("minecraft:grass_block").tileForFace(0);
        final int grassSideTile = OrionLodBlockAtlas.resolve("minecraft:grass_block").tileForFace(2);
        final int dirtTile = OrionLodBlockAtlas.resolve("minecraft:dirt").tileForFace(0);
        final int waterTile = OrionLodBlockAtlas.resolve("minecraft:water").tileForFace(0);
        final int stoneTile = OrionLodBlockAtlas.resolve("minecraft:stone").tileForFace(0);

        final Map<Long, OrionMcaChunkDecoder.DecodedChunk> mcaCache = sampleStep < 16 ? new HashMap<>(64) : null;
        final int procStride = (lod >= 4) ? 8 : ((lod == 3) ? 4 : 2);
        final int cDim = (gridDim / procStride) + 1;
        int[] coarseY = null;
        @SuppressWarnings("unchecked")
        Holder<Biome>[] coarseBiome = null;
        String[] coarseBiomeId = null;

        for (int gz = 0; gz < gridDim; gz++) {
            if (isCancelled.getAsBoolean()) {
                return null;
            }
            final int wz = baseZ + gz * sampleStep + (sampleStep >> 1);
            final int cz = wz >> 4;
            final int lz = wz & 15;
            for (int gx = 0; gx < gridDim; gx++) {
                final int wx = baseX + gx * sampleStep + (sampleStep >> 1);
                final int cx = wx >> 4;
                final int lx = wx & 15;
                final int idx = gz * gridDim + gx;

                final long cKey = ChunkPos.pack(cx, cz);
                final OrionVoxelLodMesher.Chunk3DData live = LIVE_CHUNKS.get(cKey);
                if (live != null) {
                    int hitWy = Integer.MIN_VALUE;
                    OrionLodBlockAtlas.BlockVisual hitVis = OrionLodBlockAtlas.BlockVisual.AIR;
                    final int maxY = live.maxActiveY();
                    final int minY = live.minActiveY();
                    for (int wy = maxY; wy >= minY; wy--) {
                        final OrionLodBlockAtlas.BlockVisual v = live.getVisual(lx, wy, lz);
                        if (v.materialByte() != OrionLodBlockAtlas.MAT_AIR) {
                            hitWy = wy;
                            hitVis = v;
                            break;
                        }
                    }
                    if (hitWy == Integer.MIN_VALUE) {
                        topY[idx] = -32768;
                        continue;
                    }
                    topY[idx] = hitWy + 1;
                    vertical.sources[idx] = (x, z, span, y) -> {
                        for (int dz = z; dz < z + span; dz++) {
                            for (int dx = x; dx < x + span; dx++) {
                                var v = live.getVisual(dx, y, dz);
                                int kind = v.materialByte();
                                if (kind == OrionLodBlockAtlas.MAT_AIR) continue;
                                int cls = switch (kind) {
                                    case OrionLodBlockAtlas.MAT_WATER -> 1;
                                    case OrionLodBlockAtlas.MAT_LEAVES -> 2;
                                    case OrionLodBlockAtlas.MAT_EMISSIVE, OrionLodBlockAtlas.MAT_LAVA -> 4;
                                    default -> v.transparentPass() ? 3 : 0;
                                };
                                return OrionLodBrickBuilder.packVoxelMat(2047, cls == 1 ? live.waterRgb : v.fallbackRgb(),
                                        cls, cls == 1 ? 1 : cls == 4 ? 15 : 0, cls == 4 ? 15 : 9);
                            }
                        }
                        return 0;
                    };
                    final int mat = hitVis.materialByte();
                    final int tTop = hitVis.topTile();
                    final int tint = hitVis.tintMode();
                    if (mat == OrionLodBlockAtlas.MAT_WATER) {
                        int waterBlocks = 1;
                        int scanY = hitWy - 1;
                        while (scanY >= minY && waterBlocks < 16
                                && live.getVisual(lx, scanY, lz).materialByte() == OrionLodBlockAtlas.MAT_WATER) {
                            waterBlocks++;
                            scanY--;
                        }
                        matId[idx] = 1;
                        tileId[idx] = tTop >= 0 ? tTop : (waterTile >= 0 ? waterTile : 4095);
                        rgb[idx] = live.waterRgb;
                        wdArr[idx] = (byte) ((waterBlocks <= 2) ? 1
                                : ((waterBlocks <= 5) ? 2
                                : ((waterBlocks <= 9) ? 4
                                : ((waterBlocks <= 18) ? 8 : 12))));
                    } else if (mat == OrionLodBlockAtlas.MAT_LEAVES || tint == OrionLodBlockAtlas.TINT_FOLIAGE) {
                        matId[idx] = 2;
                        tileId[idx] = tTop >= 0 ? tTop : 4095;
                        rgb[idx] = switch (tint) {
                            case OrionLodBlockAtlas.TINT_SPRUCE -> 0x5B865B;
                            case OrionLodBlockAtlas.TINT_BIRCH -> 0x80AD5E;
                            case OrionLodBlockAtlas.TINT_NONE, OrionLodBlockAtlas.TINT_CHERRY -> 0xFFFFFF;
                            default -> live.foliageRgb;
                        };
                        wdArr[idx] = 0;
                    } else if (mat == OrionLodBlockAtlas.MAT_EMISSIVE || mat == OrionLodBlockAtlas.MAT_LAVA) {
                        matId[idx] = 4;
                        tileId[idx] = tTop >= 0 ? tTop : 4095;
                        rgb[idx] = hitVis.fallbackRgb();
                        wdArr[idx] = 15;
                    } else {
                        matId[idx] = 0;
                        tileId[idx] = tTop >= 0 ? tTop : 4095;
                        rgb[idx] = (tint == OrionLodBlockAtlas.TINT_GRASS || tTop == grassTile)
                                ? live.grassRgb
                                : ((tTop >= 0) ? 0xFFFFFF : hitVis.fallbackRgb());
                        wdArr[idx] = 0;
                    }
                    sideTile[idx] = hitVis.sideTile() >= 0
                            ? hitVis.sideTile()
                            : (stoneTile >= 0 ? stoneTile : (dirtTile >= 0 ? dirtTile : 4095));
                    sideRgb[idx] = 0xFFFFFF;
                    continue;
                }

                OrionMcaChunkDecoder.DecodedChunk dec;
                // At L4+ each cell addresses a distinct chunk, including missing chunks.
                if (mcaCache == null) {
                    dec = OrionMcaChunkDecoder.readChunkDirect(ctx.directMcaReader, cx, cz, ctx.dimKind);
                } else if (mcaCache.containsKey(cKey)) {
                    dec = mcaCache.get(cKey);
                } else {
                    dec = OrionMcaChunkDecoder.readChunkDirect(ctx.directMcaReader, cx, cz, ctx.dimKind);
                    mcaCache.put(cKey, dec);
                }

                if (dec != null) {
                    final int lx0 = (baseX + gx * sampleStep) & 15;
                    final int lz0 = (baseZ + gz * sampleStep) & 15;
                    sources[idx] = dec;
                    vertical.sources[idx] = dec;
                    OrionMcaChunkDecoder.sampleFootprint(dec, lx0, lz0, sampleStep, ctx.seaLevel, colBuf, 0);
                    night[idx] = dec.nightFootprint(lx0, lz0, sampleStep);
                    // One additional disk-only probe per 2x2 outer cells at most.
                    // Keep the primary height/material and never request world generation.
                    if (lod >= 5 && ((gx ^ (gz >> 1)) & 1) == 0 && (gz & 1) == 0) {
                        int half = sampleStep >> 5;
                        int ox = ((gz & 2) == 0) ? -half : half - 1;
                        int oz = ox == 0 ? -1 : ((gx & 2) == 0 ? -half : half - 1);
                        var other = OrionMcaChunkDecoder.readChunkDirect(ctx.directMcaReader, cx + ox, cz + oz, ctx.dimKind);
                        if (other != null) {
                            int extra = other.nightFootprint(0, 0, 16);
                            int primary = night[idx];
                            int family = ((extra & 255) > (primary & 255) ? extra : primary) & 0x700;
                            night[idx] = family | (((extra & 255) + (primary & 255) + 1) >> 1);
                        }
                    }
                } else if (ctx.isFlat) {
                    final int flatRgb = calibratedGrassTintRgb;
                    OrionLodColorPalette.writeColumn(
                            colBuf, 0,
                            effFlatTopY, effFlatTopY - 4,
                            (flatRgb >> 16) & 0xFF, (flatRgb >> 8) & 0xFF, flatRgb & 0xFF,
                            ctx.flatMatId, ctx.flatMatId == OrionLodBlockAtlas.MAT_WATER, flatValid,
                            0x7C, 0x7C, 0x7C, 255, 16);
                } else if (allowProc) {
                    if (coarseY == null) {
                        coarseY = new int[cDim * cDim];
                        @SuppressWarnings("unchecked")
                        final Holder<Biome>[] tmpB = new Holder[cDim * cDim];
                        coarseBiome = tmpB;
                        coarseBiomeId = new String[cDim * cDim];
                        for (int iz = 0; iz < cDim; iz++) {
                            if (isCancelled.getAsBoolean()) {
                                return null;
                            }
                            final int swz = baseZ + iz * procStride * sampleStep + (sampleStep >> 1);
                            final int sqz = QuartPos.fromBlock(swz);
                            for (int ix = 0; ix < cDim; ix++) {
                                final int swx = baseX + ix * procStride * sampleStep + (sampleStep >> 1);
                                final int sy = ctx.generator.getBaseHeight(
                                        swx, swz, Heightmap.Types.OCEAN_FLOOR_WG, ctx.heightAccessor, ctx.randomState);
                                final int ci = iz * cDim + ix;
                                coarseY[ci] = sy;
                                final int sqx = QuartPos.fromBlock(swx);
                                final int sqy = Math.max(QuartPos.fromBlock(ctx.heightAccessor.getMinY()),
                                        Math.min(QuartPos.fromBlock(sy), quarterSampleY + 60));
                                final Holder<Biome> hb = ctx.biomeResolver.getNoiseBiome(sqx, sqy, sqz);
                                coarseBiome[ci] = hb;
                                String bid = "";
                                if (hb != null && hb.unwrapKey().isPresent()) {
                                    bid = hb.unwrapKey().get().identifier().getPath();
                                }
                                coarseBiomeId[ci] = bid;
                            }
                        }
                    }

                    final int cx0 = gx / procStride;
                    final int cz0 = gz / procStride;
                    final int cx1 = Math.min(cDim - 1, cx0 + 1);
                    final int cz1 = Math.min(cDim - 1, cz0 + 1);
                    final double fx = (gx % procStride) / (double) procStride;
                    final double fz = (gz % procStride) / (double) procStride;
                    final int y00 = coarseY[cz0 * cDim + cx0];
                    final int y10 = coarseY[cz0 * cDim + cx1];
                    final int y01 = coarseY[cz1 * cDim + cx0];
                    final int y11 = coarseY[cz1 * cDim + cx1];
                    final double iy0 = y00 + (y10 - y00) * fx;
                    final double iy1 = y01 + (y11 - y01) * fx;
                    final int surfY = (int) Math.round(iy0 + (iy1 - iy0) * fz);
                    final int floorY = surfY;

                    final int nIx = Math.min(cDim - 1, (int) Math.round(gx / (double) procStride));
                    final int nIz = Math.min(cDim - 1, (int) Math.round(gz / (double) procStride));
                    final Holder<Biome> biome = coarseBiome[nIz * cDim + nIx];
                    final String biomeId = coarseBiomeId[nIz * cDim + nIx];

                    OrionLodColorPalette.resolveProceduralCell(
                            wx, wz, surfY, floorY, ctx.seaLevel,
                            ctx.dimKind, biome, biomeId, sampleStep, colBuf, 0);
                    if (ctx.dimKind == 0 && surfY >= ctx.seaLevel && isForestedBiome(biomeId)) {
                        final int fc = (biome != null) ? biome.value().getFoliageColor() : 0x59AE30;
                        if (lod <= 2) {
                            int h = Math.floorDiv(wx, 4) * 374761393 + Math.floorDiv(wz, 4) * 668265263;
                            h = (h ^ (h >>> 13)) * 1274126177;
                            h ^= (h >>> 16);
                            if (((h & 0x7FFFFFFF) % 100) < 50) {
                                int extra = 2 + ((h >>> 8) & 1);
                                OrionLodColorPalette.writeColumn(
                                        colBuf, 0,
                                        surfY + extra, surfY,
                                        (fc >> 16) & 0xFF, (fc >> 8) & 0xFF, fc & 0xFF,
                                        OrionLodColorPalette.MAT_FOLIAGE, false, true,
                                        (fc >> 16) & 0xFF, (fc >> 8) & 0xFF, fc & 0xFF, 255, 0);
                            }
                        } else if (lod == 3) {
                            int h = Math.floorDiv(wx, 8) * 374761393 + Math.floorDiv(wz, 8) * 668265263;
                            h = (h ^ (h >>> 13)) * 1274126177;
                            h ^= (h >>> 16);
                            if (((h & 0x7FFFFFFF) % 100) < 60) {
                                int extra = 1 + ((h >>> 8) & 1);
                                OrionLodColorPalette.writeColumn(
                                        colBuf, 0,
                                        surfY + extra, surfY,
                                        (fc >> 16) & 0xFF, (fc >> 8) & 0xFF, fc & 0xFF,
                                        OrionLodColorPalette.MAT_FOLIAGE, false, true,
                                        (fc >> 16) & 0xFF, (fc >> 8) & 0xFF, fc & 0xFF, 255, 0);
                            }
                        } else {
                            OrionLodColorPalette.writeColumn(
                                    colBuf, 0,
                                    surfY + 1, floorY,
                                    (fc >> 16) & 0xFF, (fc >> 8) & 0xFF, fc & 0xFF,
                                    OrionLodColorPalette.MAT_FOLIAGE, false, true,
                                    (fc >> 16) & 0xFF, (fc >> 8) & 0xFF, fc & 0xFF, 255, 0);
                        }
                    }
                } else {
                    topY[idx] = -32768;
                    continue;
                }

                final int colTopY = colBuf.getShort(0);
                final int flags = colBuf.get(7) & 0xFF;
                if ((flags & 0x10) == 0 || colTopY <= -32000) {
                    topY[idx] = -32768;
                    continue;
                }
                final int r = colBuf.get(4) & 0xFF;
                final int g = colBuf.get(5) & 0xFF;
                final int b = colBuf.get(6) & 0xFF;
                final int sr = colBuf.get(8) & 0xFF;
                final int sg = colBuf.get(9) & 0xFF;
                final int sb = colBuf.get(10) & 0xFF;
                final int wd = colBuf.get(12) & 0xFF;
                final int rawMat = flags & 0x07;
                final boolean isWater = (rawMat == OrionLodColorPalette.MAT_WATER) || ((flags & 0x08) != 0);

                topY[idx] = colTopY;
                if (isWater) {
                    matId[idx] = 1;
                    tileId[idx] = waterTile >= 0 ? waterTile : 4095;
                    rgb[idx] = (r << 16) | (g << 8) | b;
                    wdArr[idx] = (byte) Math.min(15, Math.max(1, wd >> 4));
                } else if (rawMat == OrionLodColorPalette.MAT_FOLIAGE) {
                    matId[idx] = 2;
                    tileId[idx] = 4095;
                    rgb[idx] = (r << 16) | (g << 8) | b;
                    wdArr[idx] = 0;
                } else if (rawMat == OrionLodColorPalette.MAT_EMISSIVE) {
                    matId[idx] = 4;
                    tileId[idx] = 4095;
                    rgb[idx] = (r << 16) | (g << 8) | b;
                    wdArr[idx] = 15;
                } else {
                    matId[idx] = (byte) ((rawMat == OrionLodColorPalette.MAT_ICE_SNOW) ? 3 : 0);
                    final boolean isGrassColor = (rawMat == OrionLodColorPalette.MAT_OPAQUE)
                            && (g >= b + 20) && (g * 100 >= r * 88) && (r <= 215);
                    tileId[idx] = (isGrassColor && grassTile >= 0)
                            ? grassTile
                            : 4095;
                    rgb[idx] = (r << 16) | (g << 8) | b;
                    final int encodedWd;
                    if (dec != null) {
                        final int fam = Math.floorMod(dec.dominantLightFamily(), 7);
                        if (wd >= 11) {
                            encodedWd = 8 + fam;
                        } else if (wd >= 5) {
                            encodedWd = 1 + fam;
                        } else {
                            encodedWd = 0;
                        }
                    } else {
                        encodedWd = 0;
                    }
                    wdArr[idx] = (byte) encodedWd;
                }
                if (tileId[idx] == grassTile && (grassSideTile >= 0 || dirtTile >= 0 || stoneTile >= 0)) {
                    sideTile[idx] = grassSideTile >= 0 ? grassSideTile : (dirtTile >= 0 ? dirtTile : stoneTile);
                    sideRgb[idx] = rgb[idx];
                } else {
                    sideTile[idx] = 4095;
                    sideRgb[idx] = (sr << 16) | (sg << 8) | sb;
                }
            }
        }

        if (skipQuads) {
            return OrionVoxelLodMesher.ColumnQuadMesh.EMPTY;
        }
        return OrionVoxelLodMesher.meshSurfaceColumnQuads(
                yStep, cellStride, topY, tileId, rgb, matId, wdArr, sideTile, sideRgb);
    }

    private static boolean isForestedBiome(String biomeId) {
        if (biomeId == null || biomeId.isEmpty())
            return false;
        return biomeId.contains("forest") || biomeId.contains("taiga") || biomeId.contains("jungle")
                || biomeId.contains("grove") || biomeId.contains("cherry") || biomeId.contains("swamp")
                || biomeId.contains("mangrove") || biomeId.contains("wooded") || biomeId.contains("savanna");
    }

    private static OrionVoxelLodMesher.Chunk3DData getOrDecode3DChunkDirect(
            OrionDirectMcaReader reader, int cx, int cz, int dimKind, int defaultGrassRgb) {
        final long key = ChunkPos.pack(cx, cz);
        OrionVoxelLodMesher.Chunk3DData c = LIVE_CHUNKS.get(key);
        if (c != null)
            return c;
        c = MCA_CHUNKS.get(key);
        if (c != null)
            return c;
        if (reader == null)
            return null;
        final CompoundTag tag = reader.readChunkNbt(cx, cz);
        if (tag == null)
            return null;
        c = OrionVoxelLodMesher.decodeChunkFromNbt(tag, cx, cz, dimKind, defaultGrassRgb);
        if (c != null) {
            MCA_CHUNKS.put(key, c);
        }
        return c;
    }

    private static long packColKey(int lod, int colX, int colZ) {
        long xBits = ((long) colX & 0xFFFFFFFL) << 28;
        long zBits = ((long) colZ & 0xFFFFFFFL);
        return ((long) (lod & 0xF) << 56) | xBits | zBits;
    }

    private static int unpackColLod(long key) {
        return (int) ((key >>> 56) & 0xFL);
    }

    private static int unpackColX(long key) {
        return ((int) ((key >>> 28) << 4)) >> 4;
    }

    private static int unpackColZ(long key) {
        return ((int) (key << 4)) >> 4;
    }

    private static int resolveDimKind(ClientLevel level) {
        final String path = level.dimension().identifier().getPath();
        if ("the_nether".equals(path))
            return 1;
        if ("the_end".equals(path))
            return 2;
        return 0;
    }

    private static String buildWorldCacheKey(Minecraft mc, ClientLevel level) {
        String worldName = "unknown";
        IntegratedServer server = mc.getSingleplayerServer();
        if (server != null) {
            String folderName = null;
            try {
                Path worldRoot = server.getWorldPath(LevelResource.ROOT).toAbsolutePath().normalize();
                if (worldRoot.getFileName() != null) {
                    folderName = worldRoot.getFileName().toString();
                }
            } catch (Throwable ignored) {
            }
            worldName = "sp_" + (folderName != null && !folderName.isEmpty()
                    ? folderName
                    : server.getWorldData().getLevelName());
        } else {
            ServerData sd = mc.getCurrentServer();
            if (sd != null && sd.ip != null && !sd.ip.isEmpty()) {
                worldName = "mp_" + sd.ip;
            }
        }
        String dim = level.dimension().identifier().getNamespace() + "_" + level.dimension().identifier().getPath();
        return sanitize(worldName) + "/" + sanitize(dim);
    }

    private static String resolveCacheDirectory(Minecraft mc, ClientLevel level, String worldKey) {
        if (worldKey == null || worldKey.isEmpty()) {
            return "";
        }
        IntegratedServer server = mc.getSingleplayerServer();
        if (server != null && level != null) {
            try {
                Path worldRoot = server.getWorldPath(LevelResource.ROOT).toAbsolutePath().normalize();
                String dimFolder = sanitize(
                        level.dimension().identifier().getNamespace() + "_" + level.dimension().identifier().getPath());
                return worldRoot.resolve("orion_lod").resolve(dimFolder).toString();
            } catch (Throwable ignored) {
            }
        }
        Path root = mc.gameDirectory.toPath().resolve("orion_lod").resolve(worldKey);
        return root.toAbsolutePath().toString();
    }

    private static String sanitize(String raw) {
        if (raw == null || raw.isEmpty()) {
            return "default";
        }
        return raw.replaceAll("[^a-zA-Z0-9._-]", "_");
    }
}
