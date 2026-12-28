// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.lod;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicLong;
import java.util.zip.Deflater;
import java.util.zip.DeflaterOutputStream;
import java.util.zip.InflaterInputStream;

/**
 * 持久化 Far-Field Voxel RT Brick 列磁盘缓存（每 4×4 列一个快速 Deflate 压缩 .obrk 区域文件）。
 * <p>
 * 按世界/维度目录（{@code <save>/orion_lod/<dim>/b_v1/}）与当前资源包 {@code atlasLayoutHash} 校验：
 * 下次重进同一存档时多线程并行反序列化磁盘 Brick，跳过 .mca 解码、离线世界生成与空心化构建，
 * 直接送入 {@code NativeVulkan.submitOrionLodColumnBricks}，实现秒级全视距恢复。
 * </p>
 */
public final class OrionLodBrickCache {

    // 'OBR2' (Brick RT v2: shallow water aux4=0 + L2-L4 real 8-dir horizon skyAO + pillar bark)
    private static final int MAGIC = 0x4F425232;
    private static final int REGION_SHIFT = 2; // 4×4 = 16 columns per region file
    private static final int REGION_MASK = (1 << REGION_SHIFT) - 1;
    private static final int SLOTS_PER_REGION = 1 << (REGION_SHIFT * 2);
    private static final int MAX_MEM_REGIONS = 256;

    static {
        Runtime.getRuntime().addShutdownHook(
                new Thread(OrionLodBrickCache::flushAll, "Orion-LOD-BrickCacheFlush"));
    }

    private static volatile Path cacheRoot = null;
    private static final ConcurrentHashMap<Long, RegionEntry> REGIONS = new ConcurrentHashMap<>(128);
    private static final AtomicLong TOUCH_SEQ = new AtomicLong(0L);
    private static final AtomicLong TOTAL_CACHE_HITS = new AtomicLong(0L);
    private static final AtomicLong TOTAL_REGION_SAVES = new AtomicLong(0L);

    private static final class RegionEntry {
        final long regionKey;
        final Path root;
        final OrionLodBrickBuilder.ColumnBricks[] slots = new OrionLodBrickBuilder.ColumnBricks[SLOTS_PER_REGION];
        boolean loaded = false;
        volatile boolean dirty = false;
        volatile long lastTouch = 0L;

        RegionEntry(long regionKey, Path root) {
            this.regionKey = regionKey;
            this.root = root;
        }
    }

    private OrionLodBrickCache() {
    }

    public static void setCacheRoot(Path root) {
        final Path prev = cacheRoot;
        if ((root == null && prev == null) || (root != null && root.equals(prev))) {
            return;
        }
        flushAll();
        REGIONS.clear();
        TOTAL_CACHE_HITS.set(0L);
        TOTAL_REGION_SAVES.set(0L);
        cacheRoot = root;
    }

    public static long getHitCount() {
        return TOTAL_CACHE_HITS.get();
    }

    public static OrionLodBrickBuilder.ColumnBricks get(int lod, int colX, int colZ) {
        final Path root = cacheRoot;
        if (root == null) {
            return null;
        }
        final int rx = colX >> REGION_SHIFT;
        final int rz = colZ >> REGION_SHIFT;
        final long rKey = packRegionKey(lod, rx, rz);
        final RegionEntry entry = getOrCreateEntry(root, rKey);
        ensureLoaded(entry);
        entry.lastTouch = TOUCH_SEQ.incrementAndGet();
        final int idx = ((colZ & REGION_MASK) << REGION_SHIFT) | (colX & REGION_MASK);
        final OrionLodBrickBuilder.ColumnBricks res;
        synchronized (entry) {
            res = entry.slots[idx];
        }
        if (res != null) {
            final long hits = TOTAL_CACHE_HITS.incrementAndGet();
            if (hits == 1L || hits == 100L || hits == 400L) {
                System.out.println("[ORION-LOD] BrickCache disk-hit=" + hits
                        + " (lod=" + lod + " col=" + colX + "," + colZ + ")");
            }
        }
        return res;
    }

    public static void put(int lod, int colX, int colZ, OrionLodBrickBuilder.ColumnBricks bricks) {
        if (bricks == null || bricks.isEmpty()) {
            return;
        }
        final Path root = cacheRoot;
        if (root == null) {
            return;
        }
        final int rx = colX >> REGION_SHIFT;
        final int rz = colZ >> REGION_SHIFT;
        final long rKey = packRegionKey(lod, rx, rz);
        final RegionEntry entry = getOrCreateEntry(root, rKey);
        ensureLoaded(entry);
        final int idx = ((colZ & REGION_MASK) << REGION_SHIFT) | (colX & REGION_MASK);
        synchronized (entry) {
            entry.slots[idx] = bricks;
            entry.dirty = true;
        }
        entry.lastTouch = TOUCH_SEQ.incrementAndGet();
    }

    /**
     * 玩家放置/破坏方块时失效对应列缓存，下次离开近场或重新排程时自动用最新实况区块覆写落盘。
     */
    public static void invalidate(int lod, int colX, int colZ) {
        final Path root = cacheRoot;
        if (root == null) {
            return;
        }
        final int rx = colX >> REGION_SHIFT;
        final int rz = colZ >> REGION_SHIFT;
        final long rKey = packRegionKey(lod, rx, rz);
        final RegionEntry entry = REGIONS.get(rKey);
        if (entry == null) {
            return;
        }
        final int idx = ((colZ & REGION_MASK) << REGION_SHIFT) | (colX & REGION_MASK);
        synchronized (entry) {
            if (entry.slots[idx] != null) {
                entry.slots[idx] = null;
                entry.dirty = true;
            }
        }
    }

    public static void clearMemoryCache() {
        flushAll();
        REGIONS.clear();
    }

    public static void flushOneDirty() {
        if (cacheRoot == null || REGIONS.isEmpty()) {
            return;
        }
        for (RegionEntry entry : REGIONS.values()) {
            if (entry.dirty) {
                flushEntry(entry);
                return;
            }
        }
    }

    public static void flushAll() {
        if (REGIONS.isEmpty()) {
            return;
        }
        int flushed = 0;
        for (RegionEntry entry : REGIONS.values()) {
            if (entry.dirty && flushEntry(entry)) {
                flushed++;
            }
        }
        if (flushed > 0) {
            System.out.println("[ORION-LOD] BrickCache flushed " + flushed
                    + " dirty region(s) (totalSaves=" + TOTAL_REGION_SAVES.get() + ")");
        }
    }

    private static RegionEntry getOrCreateEntry(Path root, long rKey) {
        RegionEntry existing = REGIONS.get(rKey);
        if (existing != null) {
            return existing;
        }
        if (REGIONS.size() >= MAX_MEM_REGIONS) {
            evictOldest();
        }
        return REGIONS.computeIfAbsent(rKey, k -> new RegionEntry(k, root));
    }

    private static void evictOldest() {
        long oldestKey = 0L;
        long oldestTick = Long.MAX_VALUE;
        boolean found = false;
        for (Map.Entry<Long, RegionEntry> e : REGIONS.entrySet()) {
            final long t = e.getValue().lastTouch;
            if (t < oldestTick) {
                oldestTick = t;
                oldestKey = e.getKey();
                found = true;
            }
        }
        if (!found) {
            return;
        }
        final RegionEntry removed = REGIONS.remove(oldestKey);
        if (removed != null && removed.dirty) {
            flushEntry(removed);
        }
    }

    private static void ensureLoaded(RegionEntry entry) {
        if (entry.loaded) {
            return;
        }
        synchronized (entry) {
            if (entry.loaded) {
                return;
            }
            loadRegionLocked(entry);
            entry.loaded = true;
        }
    }

    private static void loadRegionLocked(RegionEntry entry) {
        final int lod = unpackLod(entry.regionKey);
        final int rx = unpackX(entry.regionKey);
        final int rz = unpackZ(entry.regionKey);
        final Path file = regionFile(entry.root, lod, rx, rz);
        if (!Files.isRegularFile(file)) {
            return;
        }
        try {
            final byte[] compressed = Files.readAllBytes(file);
            try (DataInputStream in = new DataInputStream(
                    new InflaterInputStream(new ByteArrayInputStream(compressed)))) {
                if (in.readInt() != MAGIC) {
                    return;
                }
                final long fileAtlasHash = in.readLong();
                if (fileAtlasHash != OrionLodBlockAtlas.getLayoutHash()) {
                    return;
                }
                for (int i = 0; i < SLOTS_PER_REGION; i++) {
                    final int brickCount = in.readInt();
                    if (brickCount <= 0) {
                        continue;
                    }
                    final int voxelCount = in.readInt();
                    if (brickCount > 65536 || voxelCount <= 0 || voxelCount > 8_000_000) {
                        return;
                    }
                    final byte[] metaBytes = new byte[brickCount * 16];
                    final byte[] maskBytes = new byte[brickCount * 64];
                    final byte[] matRaw = new byte[voxelCount * 4];
                    in.readFully(metaBytes);
                    in.readFully(maskBytes);
                    in.readFully(matRaw);
                    final int[] voxelMats = new int[voxelCount];
                    ByteBuffer.wrap(matRaw).order(ByteOrder.LITTLE_ENDIAN).asIntBuffer().get(voxelMats);
                    if (entry.slots[i] == null) {
                        entry.slots[i] = new OrionLodBrickBuilder.ColumnBricks(
                                metaBytes, maskBytes, voxelMats, brickCount);
                    }
                }
            }
        } catch (Throwable ignored) {
        }
    }

    private static boolean flushEntry(RegionEntry entry) {
        final OrionLodBrickBuilder.ColumnBricks[] snapshot = new OrionLodBrickBuilder.ColumnBricks[SLOTS_PER_REGION];
        boolean anyData = false;
        synchronized (entry) {
            if (!entry.dirty) {
                return false;
            }
            entry.dirty = false;
            for (int i = 0; i < SLOTS_PER_REGION; i++) {
                snapshot[i] = entry.slots[i];
                if (snapshot[i] != null && !snapshot[i].isEmpty()) {
                    anyData = true;
                }
            }
        }
        if (!anyData || entry.root == null) {
            return false;
        }

        final int lod = unpackLod(entry.regionKey);
        final int rx = unpackX(entry.regionKey);
        final int rz = unpackZ(entry.regionKey);
        final Path file = regionFile(entry.root, lod, rx, rz);
        try {
            Files.createDirectories(file.getParent());
            final ByteArrayOutputStream baos = new ByteArrayOutputStream(32768);
            final Deflater deflater = new Deflater(Deflater.BEST_SPEED);
            try (DataOutputStream out = new DataOutputStream(new DeflaterOutputStream(baos, deflater, 8192))) {
                out.writeInt(MAGIC);
                out.writeLong(OrionLodBlockAtlas.getLayoutHash());
                for (int i = 0; i < SLOTS_PER_REGION; i++) {
                    final OrionLodBrickBuilder.ColumnBricks cb = snapshot[i];
                    if (cb == null || cb.isEmpty()) {
                        out.writeInt(0);
                        continue;
                    }
                    final int[] mats = cb.voxelMats();
                    out.writeInt(cb.brickCount());
                    out.writeInt(mats.length);
                    out.write(cb.metaBytes());
                    out.write(cb.maskBytes());
                    final byte[] matRaw = new byte[mats.length * 4];
                    ByteBuffer.wrap(matRaw).order(ByteOrder.LITTLE_ENDIAN).asIntBuffer().put(mats);
                    out.write(matRaw);
                }
            } finally {
                deflater.end();
            }
            final Path tmp = file.resolveSibling(
                    file.getFileName().toString() + "." + Thread.currentThread().threadId() + ".tmp");
            Files.write(tmp, baos.toByteArray());
            Files.move(tmp, file, StandardCopyOption.REPLACE_EXISTING);
            TOTAL_REGION_SAVES.incrementAndGet();
            return true;
        } catch (IOException ignored) {
            return false;
        }
    }

    private static Path regionFile(Path root, int lod, int rx, int rz) {
        return root.resolve("b_v1").resolve((lod >= 2 ? "vertical5_lod" : "lod") + lod + "_r." + rx + "." + rz + ".obrk");
    }

    private static long packRegionKey(int lod, int rx, int rz) {
        final long xBits = ((long) rx & 0xFFFFFFFL) << 28;
        final long zBits = ((long) rz & 0xFFFFFFFL);
        return ((long) (lod & 0xF) << 56) | xBits | zBits;
    }

    private static int unpackLod(long key) {
        return (int) ((key >>> 56) & 0xFL);
    }

    private static int unpackX(long key) {
        return ((int) ((key >>> 28) << 4)) >> 4;
    }

    private static int unpackZ(long key) {
        return ((int) (key << 4)) >> 4;
    }
}
