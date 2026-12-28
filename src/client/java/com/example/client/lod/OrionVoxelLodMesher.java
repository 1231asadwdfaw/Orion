// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.lod;

import net.minecraft.core.BlockPos;
import net.minecraft.core.Holder;
import net.minecraft.core.QuartPos;
import net.minecraft.core.registries.BuiltInRegistries;
import net.minecraft.nbt.CompoundTag;
import net.minecraft.nbt.ListTag;
import net.minecraft.server.level.ChunkMap;
import net.minecraft.world.level.ChunkPos;
import net.minecraft.world.level.biome.Biome;
import net.minecraft.world.level.block.Block;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.block.state.properties.BlockStateProperties;
import net.minecraft.world.level.chunk.ChunkAccess;
import net.minecraft.world.level.chunk.LevelChunk;
import net.minecraft.world.level.chunk.LevelChunkSection;

import java.io.ByteArrayOutputStream;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.concurrent.ConcurrentHashMap;

/**
 * 全 3D 体素面剔除 + 2D 贪心合并网格构建器（Tier 1 远景 RT LOD）。
 * <p>支持 LOD0（1×1×1 精确方块，16×16 区块）与 LOD1（2×2×2 3D 体素，32×32 四区块），
 * 生成 64-byte/quad 紧凑顶点流供 {@code NativeVulkan.uploadVoxyLodMesh} 写入 Vulkan TLAS。</p>
 */
public final class OrionVoxelLodMesher {

    private static final ConcurrentHashMap<Block, OrionLodBlockAtlas.BlockVisual> BLOCK_VISUAL_CACHE =
            new ConcurrentHashMap<>(512);

    private OrionVoxelLodMesher() {
    }

    public static OrionLodBlockAtlas.BlockVisual resolveBlock(BlockState bs) {
        if (bs == null || bs.isAir()) {
            return OrionLodBlockAtlas.BlockVisual.AIR;
        }
        final Block block = bs.getBlock();
        OrionLodBlockAtlas.BlockVisual v = BLOCK_VISUAL_CACHE.get(block);
        if (v != null) {
            return v;
        }
        String key = BuiltInRegistries.BLOCK.getKey(block).toString();
        v = OrionLodBlockAtlas.resolve(key);
        if (BLOCK_VISUAL_CACHE.size() < 4096) {
            BLOCK_VISUAL_CACHE.putIfAbsent(block, v);
        }
        return v;
    }

    public static void clearBlockCache() {
        BLOCK_VISUAL_CACHE.clear();
    }

    public static final class Chunk3DData {
        public final int cx;
        public final int cz;
        public final int minSectionY;
        public final int sectionCount;
        public final int grassRgb;
        public final int foliageRgb;
        public final int waterRgb;
        public final List<OrionLodBlockAtlas.BlockVisual> palette;
        public final short[][] sectionBlocks; // null = 全空气
        public final byte[][] sectionBlockLight;
        public final int dominantLightFamily;

        public Chunk3DData(
                int cx, int cz, int minSectionY, int sectionCount,
                int grassRgb, int foliageRgb, int waterRgb,
                List<OrionLodBlockAtlas.BlockVisual> palette,
                short[][] sectionBlocks
        ) {
            this(cx, cz, minSectionY, sectionCount, grassRgb, foliageRgb, waterRgb, palette, sectionBlocks, null, 0);
        }

        public Chunk3DData(
                int cx, int cz, int minSectionY, int sectionCount,
                int grassRgb, int foliageRgb, int waterRgb,
                List<OrionLodBlockAtlas.BlockVisual> palette,
                short[][] sectionBlocks,
                byte[][] sectionBlockLight
        ) {
            this(cx, cz, minSectionY, sectionCount, grassRgb, foliageRgb, waterRgb, palette, sectionBlocks, sectionBlockLight, 0);
        }

        public Chunk3DData(
                int cx, int cz, int minSectionY, int sectionCount,
                int grassRgb, int foliageRgb, int waterRgb,
                List<OrionLodBlockAtlas.BlockVisual> palette,
                short[][] sectionBlocks,
                byte[][] sectionBlockLight,
                int dominantLightFamily
        ) {
            this.cx = cx;
            this.cz = cz;
            this.minSectionY = minSectionY;
            this.sectionCount = sectionCount;
            this.grassRgb = grassRgb;
            this.foliageRgb = foliageRgb;
            this.waterRgb = waterRgb;
            this.palette = palette;
            this.sectionBlocks = sectionBlocks;
            this.sectionBlockLight = sectionBlockLight;
            this.dominantLightFamily = dominantLightFamily;
        }

        public int getBlockLight(int lx, int worldY, int lz) {
            if (sectionBlockLight == null) {
                return 0;
            }
            final int secIdx = (worldY >> 4) - minSectionY;
            if (secIdx < 0 || secIdx >= sectionCount) {
                return 0;
            }
            final byte[] arr = sectionBlockLight[secIdx];
            if (arr == null) {
                return 0;
            }
            final int ly = worldY & 15;
            final int idx = (ly << 8) | (lz << 4) | lx;
            final int b = arr[idx >> 1] & 0xFF;
            return (idx & 1) == 0 ? (b & 0xF) : (b >>> 4);
        }

        public OrionLodBlockAtlas.BlockVisual getVisual(int lx, int worldY, int lz) {
            final int secIdx = (worldY >> 4) - minSectionY;
            if (secIdx < 0 || secIdx >= sectionCount) {
                return OrionLodBlockAtlas.BlockVisual.AIR;
            }
            final short[] arr = sectionBlocks[secIdx];
            if (arr == null) {
                return OrionLodBlockAtlas.BlockVisual.AIR;
            }
            final int ly = worldY & 15;
            final int pid = arr[((ly << 8) | (lz << 4) | lx)] & 0xFFFF;
            if (pid <= 0 || pid >= palette.size()) {
                return OrionLodBlockAtlas.BlockVisual.AIR;
            }
            return palette.get(pid);
        }

        // Exclusive top of the uninterrupted opaque foundation. A single
        // opening in a section stops pruning for that whole chunk.
        private volatile int opaqueTop = Integer.MIN_VALUE;
        int foundationTop(int floor) {
            int cached = opaqueTop;
            if (cached != Integer.MIN_VALUE) return cached;
            int y = floor;
            short[] previous = null;
            outer: for (; y + 16 <= (minSectionY + sectionCount) * 16; y += 16) {
                int idx = (y >> 4) - minSectionY;
                if (idx < 0 || sectionBlocks[idx] == null) break;
                short[] cells = sectionBlocks[idx];
                if (cells == previous) continue;
                int last = -1;
                for (short raw : cells) {
                    int id = raw & 65535;
                    if (id == last) continue;
                    if (id == 0 || id >= palette.size()) break outer;
                    var v = palette.get(id);
                    if (v.materialByte() != OrionLodBlockAtlas.MAT_OPAQUE ||
                            !v.occluder() || v.transparentPass() || v.alphaByte() != 255) break outer;
                    last = id;
                }
                previous = cells;
            }
            opaqueTop = y;
            return y;
        }

        public int minActiveY() {
            for (int i = 0; i < sectionCount; i++) {
                if (sectionBlocks[i] != null) {
                    return (minSectionY + i) << 4;
                }
            }
            return 0;
        }

        public int maxActiveY() {
            for (int i = sectionCount - 1; i >= 0; i--) {
                if (sectionBlocks[i] != null) {
                    return ((minSectionY + i) << 4) + 15;
                }
            }
            return -1;
        }
    }

    public record BuiltMesh(
            int originX,
            int originY,
            int originZ,
            int width,
            int dataPointWidth,
            byte[] opaqueBytes,
            byte[] transparentBytes
    ) {
        public boolean isEmpty() {
            return opaqueBytes.length == 0 && transparentBytes.length == 0;
        }
    }

    public static Chunk3DData captureLiveChunk(LevelChunk chunk, int dimKind) {
        return captureChunkAccess(chunk, dimKind);
    }

    public static Chunk3DData captureChunkAccess(ChunkAccess chunk, int dimKind) {
        if (chunk == null) {
            return null;
        }
        final int cx = chunk.getPos().x();
        final int cz = chunk.getPos().z();
        final LevelChunkSection[] sections = chunk.getSections();
        final int minSecY = chunk.getMinSectionY();
        final int secCount = sections.length;

        final List<OrionLodBlockAtlas.BlockVisual> palette = new ArrayList<>(64);
        palette.add(OrionLodBlockAtlas.BlockVisual.AIR);
        final Map<OrionLodBlockAtlas.BlockVisual, Short> palIndex = new HashMap<>(64);
        palIndex.put(OrionLodBlockAtlas.BlockVisual.AIR, (short) 0);

        // Palette indices belong to this capture only. Never share them across
        // workers, chunks or atlas reloads. A zero index can still contribute light.
        record CaptureState(short paletteIndex, int lightFamily) {}
        final var states = new IdentityHashMap<BlockState, CaptureState>(64);
        final short[][] secBlocks = new short[secCount][];
        boolean anyNonAir = false;
        final int[] lightFamCounts = new int[7];

        for (int s = 0; s < secCount; s++) {
            final LevelChunkSection sec = sections[s];
            if (sec == null || sec.hasOnlyAir()) {
                continue;
            }
            final int baseY = (minSecY + s) << 4;
            if (dimKind == 1 && baseY >= 120) {
                continue;
            }
            final short[] arr = new short[4096];
            boolean secNonAir = false;
            for (int ly = 0; ly < 16; ly++) {
                if (dimKind == 1 && (baseY + ly) >= 120) {
                    continue;
                }
                for (int lz = 0; lz < 16; lz++) {
                    for (int lx = 0; lx < 16; lx++) {
                        final BlockState bs = sec.getBlockState(lx, ly, lz);
                        if (bs.isAir()) {
                            continue;
                        }
                        CaptureState state = states.get(bs);
                        if (state == null) {
                            final boolean unlit = bs.hasProperty(BlockStateProperties.LIT)
                                    && !bs.getValue(BlockStateProperties.LIT);
                            final String bKey = BuiltInRegistries.BLOCK.getKey(bs.getBlock()).toString();
                            final int family = OrionLodBlockAtlas.lightColorFamilyForBlock(bKey, unlit);
                            final OrionLodBlockAtlas.BlockVisual vis = OrionLodBlockAtlas.resolve(bKey, unlit);
                            short index = 0;
                            if (vis.materialByte() != OrionLodBlockAtlas.MAT_AIR) {
                                final Short known = palIndex.get(vis);
                                if (known != null) {
                                    index = known;
                                } else if (palette.size() < 32767) {
                                    index = (short) palette.size();
                                    palette.add(vis);
                                    palIndex.put(vis, index);
                                }
                            }
                            state = new CaptureState(index, family);
                            states.put(bs, state);
                        }
                        final int lf = state.lightFamily();
                        if (lf >= 0 && lf < lightFamCounts.length) {
                            lightFamCounts[lf]++;
                        }
                        if (state.paletteIndex() == 0) {
                            continue;
                        }
                        arr[(ly << 8) | (lz << 4) | lx] = state.paletteIndex();
                        secNonAir = true;
                    }
                }
            }
            if (secNonAir) {
                secBlocks[s] = arr;
                anyNonAir = true;
            }
        }

        if (!anyNonAir) {
            return null;
        }

        int grassRgb = 0x79C05A;
        int foliageRgb = 0x59AE30;
        int waterRgb = 0x3F76E4;
        try {
            final int midX = (cx << 4) + 8;
            final int midZ = (cz << 4) + 8;
            final Holder<Biome> biomeHolder = chunk.getNoiseBiome(
                    QuartPos.fromBlock(midX),
                    QuartPos.fromBlock(Math.max(chunk.getMinY(), 64)),
                    QuartPos.fromBlock(midZ)
            );
            if (biomeHolder != null) {
                final Biome b = biomeHolder.value();
                grassRgb = b.getGrassColor(midX, midZ);
                foliageRgb = b.getFoliageColor();
                waterRgb = b.getWaterColor();
            }
        } catch (Throwable ignored) {
        }

        int domLightFam = 0;
        int bestLightCount = 0;
        for (int f = 0; f < 7; f++) {
            if (lightFamCounts[f] > bestLightCount) {
                bestLightCount = lightFamCounts[f];
                domLightFam = f;
            }
        }
        return new Chunk3DData(cx, cz, minSecY, secCount, grassRgb, foliageRgb, waterRgb, palette, secBlocks, null, domLightFam);
    }

    public static Chunk3DData decodeChunkFromNbt(CompoundTag root, int cx, int cz, int dimKind, int defaultGrassRgb) {
        return decodeNbtChunk(root, cx, cz, dimKind, defaultGrassRgb);
    }

    public static Chunk3DData readChunkFromMca(ChunkMap chunkMap, int cx, int cz, int dimKind) {
        return readChunkFromMca(chunkMap, cx, cz, dimKind, 0x79C05A);
    }

    public static Chunk3DData readChunkFromMca(ChunkMap chunkMap, int cx, int cz, int dimKind, int defaultGrassRgb) {
        if (chunkMap == null) {
            return null;
        }
        try {
            final Optional<CompoundTag> opt = chunkMap.read(new ChunkPos(cx, cz)).join();
            if (opt == null || opt.isEmpty()) {
                return null;
            }
            return decodeNbtChunk(opt.get(), cx, cz, dimKind, defaultGrassRgb);
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static Chunk3DData decodeNbtChunk(CompoundTag root, int cx, int cz, int dimKind, int defaultGrassRgb) {
        if (root == null) {
            return null;
        }
        final int dataVersion = root.getIntOr("DataVersion", 0);
        final CompoundTag levelTag = root.getCompoundOrEmpty("Level");
        ListTag secList = root.getListOrEmpty("sections");
        if (secList.isEmpty()) {
            secList = root.getListOrEmpty("Sections");
        }
        if (secList.isEmpty() && !levelTag.isEmpty()) {
            secList = levelTag.getListOrEmpty("Sections");
            if (secList.isEmpty()) {
                secList = levelTag.getListOrEmpty("sections");
            }
        }
        if (secList.isEmpty()) {
            return null;
        }

        int minSecY = Integer.MAX_VALUE;
        int maxSecY = Integer.MIN_VALUE;
        for (int i = 0; i < secList.size(); i++) {
            final CompoundTag sec = secList.getCompoundOrEmpty(i);
            final int sy = sec.getByteOr("Y", (byte) 0);
            if (sy < minSecY) minSecY = sy;
            if (sy > maxSecY) maxSecY = sy;
        }
        if (minSecY > maxSecY) {
            return null;
        }
        final int secCount = maxSecY - minSecY + 1;
        // Signed section Y spans up to 254 build sections plus two light borders.
        if (secCount <= 0 || secCount > 256) {
            return null;
        }

        final List<OrionLodBlockAtlas.BlockVisual> palette = new ArrayList<>(64);
        palette.add(OrionLodBlockAtlas.BlockVisual.AIR);
        final Map<OrionLodBlockAtlas.BlockVisual, Short> palIndex = new HashMap<>(64);
        palIndex.put(OrionLodBlockAtlas.BlockVisual.AIR, (short) 0);

        final short[][] secBlocks = new short[secCount][];
        final byte[][] secBlockLight = new byte[secCount][];
        boolean anyNonAir = false;
        final int[] lightFamCounts = new int[7];
        String bestBiome = "";
        int bestBiomeSy = Integer.MIN_VALUE;
        short[] lastUniform = null;
        boolean bestNonCave = false;

        for (int i = 0; i < secList.size(); i++) {
            final CompoundTag sec = secList.getCompoundOrEmpty(i);
            final int sy = sec.getByteOr("Y", (byte) 0);
            final int baseY = sy << 4;
            if (dimKind == 1 && baseY >= 120) {
                continue;
            }
            final CompoundTag biomesTag = sec.getCompoundOrEmpty("biomes");
            if (!biomesTag.isEmpty()) {
                final ListTag bPal = biomesTag.getListOrEmpty("palette");
                if (!bPal.isEmpty()) {
                    final String bName = OrionMcaChunkDecoder.extractPaletteName(bPal, 0, "");
                    if (!bName.isEmpty()) {
                        final boolean nonCave = !bName.contains("cave") && !bName.contains("deep_dark");
                        if ((nonCave && !bestNonCave) || (nonCave == bestNonCave && sy > bestBiomeSy)) {
                            bestBiome = bName;
                            bestBiomeSy = sy;
                            bestNonCave = nonCave;
                        }
                    }
                }
            }

            final CompoundTag blockStates = sec.getCompoundOrEmpty("block_states");
            final ListTag palList = !blockStates.isEmpty()
                    ? blockStates.getListOrEmpty("palette")
                    : sec.getListOrEmpty("Palette");
            if (palList.isEmpty()) {
                continue;
            }

            final short[] localToGlobal = new short[palList.size()];
            boolean anyLocalNonAir = false;
            for (int p = 0; p < palList.size(); p++) {
                final String name = OrionMcaChunkDecoder.extractPaletteName(palList, p, "minecraft:air");
                final boolean litFalse = OrionMcaChunkDecoder.isPaletteLitFalse(palList, p);
                final int lf = OrionLodBlockAtlas.lightColorFamilyForBlock(name, litFalse);
                if (lf >= 0 && lf < 7) {
                    lightFamCounts[lf]++;
                }
                final OrionLodBlockAtlas.BlockVisual vis = OrionLodBlockAtlas.resolve(name, litFalse);
                if (vis.materialByte() == OrionLodBlockAtlas.MAT_AIR) {
                    localToGlobal[p] = 0;
                    continue;
                }
                Short gid = palIndex.get(vis);
                if (gid == null) {
                    if (palette.size() >= 32767) {
                        localToGlobal[p] = 0;
                        continue;
                    }
                    gid = (short) palette.size();
                    palette.add(vis);
                    palIndex.put(vis, gid);
                }
                localToGlobal[p] = gid;
                anyLocalNonAir = true;
            }
            if (!anyLocalNonAir) {
                continue;
            }

            // Section arrays are immutable after decode. Share repeated solid strata.
            final short[] arr;
            if (palList.size() == 1) {
                if (lastUniform == null || lastUniform[0] != localToGlobal[0]) {
                    lastUniform = new short[4096];
                    Arrays.fill(lastUniform, localToGlobal[0]);
                }
                arr = lastUniform;
            } else {
                arr = new short[4096];
                final Optional<long[]> dataOpt = !blockStates.isEmpty()
                        ? blockStates.getLongArray("data")
                        : sec.getLongArray("BlockStates");
                if (dataOpt.isEmpty()) {
                    continue;
                }
                final long[] data = dataOpt.get();
                final int bits = Math.max(4, 32 - Integer.numberOfLeadingZeros(palList.size() - 1));
                final int perLong = 64 / bits;
                final long mask = (1L << bits) - 1L;
                final int expectedNonSpanningLongs = (4096 + perLong - 1) / perLong;
                final boolean spanning = (dataVersion > 0 && dataVersion < 2529) || data.length < expectedNonSpanningLongs;
                if (spanning) {
                    for (int idx = 0; idx < 4096; idx++) {
                        final int startBit = idx * bits;
                        final int longIdx = startBit >>> 6;
                        if (longIdx >= data.length) {
                            break;
                        }
                        final int bitOff = startBit & 63;
                        long val = data[longIdx] >>> bitOff;
                        if (bitOff + bits > 64 && longIdx + 1 < data.length) {
                            val |= data[longIdx + 1] << (64 - bitOff);
                        }
                        final int palId = (int) (val & mask);
                        if (palId >= 0 && palId < localToGlobal.length) {
                            arr[idx] = localToGlobal[palId];
                        }
                    }
                } else {
                    for (int idx = 0; idx < 4096; idx++) {
                        final int longIdx = idx / perLong;
                        if (longIdx >= data.length) {
                            break;
                        }
                        final int bitOff = (idx % perLong) * bits;
                        final int palId = (int) ((data[longIdx] >>> bitOff) & mask);
                        if (palId >= 0 && palId < localToGlobal.length) {
                            arr[idx] = localToGlobal[palId];
                        }
                    }
                }
                if (dimKind == 1 && baseY + 15 >= 120) {
                    for (int ly = Math.max(0, 120 - baseY); ly < 16; ly++) {
                        Arrays.fill(arr, ly << 8, (ly + 1) << 8, (short) 0);
                    }
                }
            }

            secBlocks[sy - minSecY] = arr;
            final byte[] blArr = sec.getByteArray("BlockLight").orElse(null);
            if (blArr != null && blArr.length >= 2048) {
                secBlockLight[sy - minSecY] = blArr;
            }
            anyNonAir = true;
        }

        if (!anyNonAir) {
            return null;
        }

        final String detectedBiome = bestBiome;
        final int grassRgb = detectedBiome.isEmpty() ? defaultGrassRgb : biomeGrassColor(detectedBiome);
        final int foliageRgb = biomeFoliageColor(detectedBiome);
        final int waterRgb = biomeWaterColor(detectedBiome);
        int domLightFam = 0;
        int bestLightCount = 0;
        for (int f = 0; f < 7; f++) {
            if (lightFamCounts[f] > bestLightCount) {
                bestLightCount = lightFamCounts[f];
                domLightFam = f;
            }
        }
        return new Chunk3DData(cx, cz, minSecY, secCount, grassRgb, foliageRgb, waterRgb, palette, secBlocks, secBlockLight, domLightFam);
    }

    public static BuiltMesh meshFlatChunk(int cx, int cz, int flatTopY, int flatRgb, int flatMatId) {
        final ByteArrayOutputStream opaqueOut = new ByteArrayOutputStream(64);
        final ByteArrayOutputStream transOut = new ByteArrayOutputStream(64);
        final int originX = cx << 4;
        final int originY = flatTopY - 1;
        final int originZ = cz << 4;

        final OrionLodBlockAtlas.BlockVisual vis = (flatMatId == OrionLodBlockAtlas.MAT_WATER)
                ? OrionLodBlockAtlas.resolve("minecraft:water")
                : OrionLodBlockAtlas.resolve("minecraft:grass_block");
        final int tileId = vis.tileForFace(0);
        final int tint = (tileId != OrionLodBlockAtlas.NO_TILE) ? flatRgb : flatRgb;
        final ByteArrayOutputStream target = vis.transparentPass() ? transOut : opaqueOut;
        writeQuad(
                target, 0,
                0, 1, 0,
                0, 1, 16,
                16, 1, 16,
                16, 1, 0,
                tileId, tint, vis.alphaByte(), vis.materialByte()
        );
        return new BuiltMesh(originX, originY, originZ, 16, 1, opaqueOut.toByteArray(), transOut.toByteArray());
    }

    public static BuiltMesh meshLod0Chunk(Chunk3DData c, Chunk3DData nx, Chunk3DData px, Chunk3DData nz, Chunk3DData pz) {
        if (c == null) {
            return null;
        }
        final int minY = c.minActiveY();
        final int maxY = c.maxActiveY();
        if (maxY < minY) {
            return null;
        }
        final int height = maxY - minY + 1;
        final int dimX = 16;
        final int dimZ = 16;

        final OrionLodBlockAtlas.BlockVisual[] grid = new OrionLodBlockAtlas.BlockVisual[dimX * height * dimZ];
        Arrays.fill(grid, OrionLodBlockAtlas.BlockVisual.AIR);
        for (int y = 0; y < height; y++) {
            final int wy = minY + y;
            final int secIdx = (wy >> 4) - c.minSectionY;
            if (secIdx < 0 || secIdx >= c.sectionCount) continue;
            final short[] arr = c.sectionBlocks[secIdx];
            if (arr == null) continue;
            final int ly = wy & 15;
            final int rowOff = y * dimX * dimZ;
            for (int lz = 0; lz < 16; lz++) {
                final int secRow = (ly << 8) | (lz << 4);
                final int gridRow = rowOff + lz * dimX;
                for (int lx = 0; lx < 16; lx++) {
                    final int pid = arr[secRow + lx] & 0xFFFF;
                    if (pid > 0 && pid < c.palette.size()) {
                        grid[gridRow + lx] = c.palette.get(pid);
                    }
                }
            }
        }

        return greedyMeshGrid(
                grid, dimX, height, dimZ,
                c.cx << 4, minY, c.cz << 4,
                1, 16,
                c.grassRgb, c.foliageRgb, c.waterRgb,
                nx, px, nz, pz
        );
    }

    public static BuiltMesh meshLod1Group(
            int gx, int gz,
            Chunk3DData c00, Chunk3DData c10, Chunk3DData c01, Chunk3DData c11,
            boolean isFlat, int flatTopY, int flatRgb, int flatMatId
    ) {
        final boolean flatValid = isFlat && flatTopY > -32000;
        if (c00 == null && c10 == null && c01 == null && c11 == null) {
            if (!flatValid) {
                return null;
            }
            final ByteArrayOutputStream opaqueOut = new ByteArrayOutputStream(64);
            final ByteArrayOutputStream transOut = new ByteArrayOutputStream(64);
            final OrionLodBlockAtlas.BlockVisual vis = (flatMatId == OrionLodBlockAtlas.MAT_WATER)
                    ? OrionLodBlockAtlas.resolve("minecraft:water")
                    : OrionLodBlockAtlas.resolve("minecraft:grass_block");
            final int tileId = vis.tileForFace(0);
            final ByteArrayOutputStream target = vis.transparentPass() ? transOut : opaqueOut;
            writeQuad(
                    target, 0,
                    0, 2, 0,
                    0, 2, 32,
                    32, 2, 32,
                    32, 2, 0,
                    tileId, flatRgb, vis.alphaByte(), vis.materialByte()
            );
            return new BuiltMesh(gx << 5, flatTopY - 2, gz << 5, 32, 2,
                    opaqueOut.toByteArray(), transOut.toByteArray());
        }
        int minY = Integer.MAX_VALUE;
        int maxY = Integer.MIN_VALUE;
        int grassRgb = flatValid ? flatRgb : 0x79C05A;
        int foliageRgb = 0x59AE30, waterRgb = 0x3F76E4;
        final Chunk3DData[] quads = {c00, c10, c01, c11};
        for (Chunk3DData c : quads) {
            if (c != null) {
                minY = Math.min(minY, c.minActiveY());
                maxY = Math.max(maxY, c.maxActiveY());
                grassRgb = c.grassRgb;
                foliageRgb = c.foliageRgb;
                waterRgb = c.waterRgb;
            }
        }
        if (flatValid) {
            minY = Math.min(minY, flatTopY - 2);
            maxY = Math.max(maxY, flatTopY - 1);
        }
        if (maxY < minY) {
            return null;
        }

        // 对齐到 2 格步长
        minY = Math.floorDiv(minY, 2) * 2;
        maxY = Math.floorDiv(maxY, 2) * 2 + 1;
        final int dimX = 16;
        final int dimZ = 16;
        final int dimY = (maxY - minY + 1) / 2;
        if (dimY <= 0) {
            return null;
        }

        final OrionLodBlockAtlas.BlockVisual flatVis = flatValid
                ? ((flatMatId == OrionLodBlockAtlas.MAT_WATER)
                        ? OrionLodBlockAtlas.resolve("minecraft:water")
                        : OrionLodBlockAtlas.resolve("minecraft:grass_block"))
                : OrionLodBlockAtlas.BlockVisual.AIR;
        final int flatCellY = flatValid ? Math.floorDiv((flatTopY - 1) - minY, 2) : -1;

        final OrionLodBlockAtlas.BlockVisual[] grid = new OrionLodBlockAtlas.BlockVisual[dimX * dimY * dimZ];
        Arrays.fill(grid, OrionLodBlockAtlas.BlockVisual.AIR);

        for (int cy = 0; cy < dimY; cy++) {
            final int wy0 = minY + cy * 2;
            for (int cz = 0; cz < dimZ; cz++) {
                final Chunk3DData cz0 = (cz < 8) ? c00 : c01;
                final Chunk3DData cz1 = (cz < 8) ? c10 : c11;
                final int localZ = (cz & 7) * 2;
                for (int cx = 0; cx < dimX; cx++) {
                    final Chunk3DData src = (cx < 8) ? cz0 : cz1;
                    if (src == null) {
                        if (flatValid && cy == flatCellY) {
                            grid[(cy * dimZ + cz) * dimX + cx] = flatVis;
                        }
                        continue;
                    }
                    final int localX = (cx & 7) * 2;
                    OrionLodBlockAtlas.BlockVisual best = OrionLodBlockAtlas.BlockVisual.AIR;
                    int bestPri = 0;
                    for (int dy = 1; dy >= 0; dy--) {
                        for (int dz = 0; dz < 2; dz++) {
                            for (int dx = 0; dx < 2; dx++) {
                                final OrionLodBlockAtlas.BlockVisual v = src.getVisual(localX + dx, wy0 + dy, localZ + dz);
                                final int pri = cellPriority(v);
                                if (pri > bestPri) {
                                    best = v;
                                    bestPri = pri;
                                }
                            }
                        }
                    }
                    grid[(cy * dimZ + cz) * dimX + cx] = best;
                }
            }
        }

        return greedyMeshGrid(
                grid, dimX, dimY, dimZ,
                gx << 5, minY, gz << 5,
                2, 32,
                grassRgb, foliageRgb, waterRgb,
                null, null, null, null
        );
    }

    private static int cellPriority(OrionLodBlockAtlas.BlockVisual v) {
        if (v.materialByte() == OrionLodBlockAtlas.MAT_AIR) return 0;
        if (v.materialByte() == OrionLodBlockAtlas.MAT_EMISSIVE || v.materialByte() == OrionLodBlockAtlas.MAT_LAVA) return 7;
        if (v.occluder()) return 5;
        if (v.materialByte() == OrionLodBlockAtlas.MAT_LEAVES) return 3;
        if (v.transparentPass() && v.materialByte() != OrionLodBlockAtlas.MAT_WATER) return 2;
        return 1; // water
    }

    private static BuiltMesh greedyMeshGrid(
            OrionLodBlockAtlas.BlockVisual[] grid,
            int dimX, int dimY, int dimZ,
            int originX, int originY, int originZ,
            int scale, int meshWidth,
            int grassRgb, int foliageRgb, int waterRgb,
            Chunk3DData nxChunk, Chunk3DData pxChunk, Chunk3DData nzChunk, Chunk3DData pzChunk
    ) {
        final ByteArrayOutputStream opaqueOut = new ByteArrayOutputStream(8192);
        final ByteArrayOutputStream transOut = new ByteArrayOutputStream(2048);

        final int maxSlice = Math.max(dimX * dimZ, Math.max(dimX * dimY, dimZ * dimY));
        final OrionLodBlockAtlas.BlockVisual[] maskVis = new OrionLodBlockAtlas.BlockVisual[maxSlice];
        final long[] maskKey = new long[maxSlice];

        // 6 个方向：0:+Y, 1:-Y, 2:+X, 3:-X, 4:+Z, 5:-Z
        for (int faceDir = 0; faceDir < 6; faceDir++) {
            final int uSize;
            final int vSize;
            final int dSize;
            if (faceDir == 0 || faceDir == 1) {
                dSize = dimY; uSize = dimX; vSize = dimZ;
            } else if (faceDir == 2 || faceDir == 3) {
                dSize = dimX; uSize = dimZ; vSize = dimY;
            } else {
                dSize = dimZ; uSize = dimX; vSize = dimY;
            }

            for (int d = 0; d < dSize; d++) {
                Arrays.fill(maskKey, 0, uSize * vSize, 0L);

                for (int v = 0; v < vSize; v++) {
                    for (int u = 0; u < uSize; u++) {
                        final int x, y, z;
                        final int nx, ny, nz;
                        if (faceDir == 0 || faceDir == 1) {
                            x = u; y = d; z = v;
                            nx = u; ny = (faceDir == 0) ? d + 1 : d - 1; nz = v;
                        } else if (faceDir == 2 || faceDir == 3) {
                            x = d; y = v; z = u;
                            nx = (faceDir == 2) ? d + 1 : d - 1; ny = v; nz = u;
                        } else {
                            x = u; y = v; z = d;
                            nx = u; ny = v; nz = (faceDir == 4) ? d + 1 : d - 1;
                        }

                        final OrionLodBlockAtlas.BlockVisual cur = grid[(y * dimZ + z) * dimX + x];
                        if (cur.materialByte() == OrionLodBlockAtlas.MAT_AIR) {
                            continue;
                        }

                        OrionLodBlockAtlas.BlockVisual nbr = OrionLodBlockAtlas.BlockVisual.AIR;
                        if (nx >= 0 && nx < dimX && ny >= 0 && ny < dimY && nz >= 0 && nz < dimZ) {
                            nbr = grid[(ny * dimZ + nz) * dimX + nx];
                        } else if (scale == 1) {
                            final int wy = originY + ny;
                            if (nx < 0 && nxChunk != null) nbr = nxChunk.getVisual(15, wy, nz);
                            else if (nx >= dimX && pxChunk != null) nbr = pxChunk.getVisual(0, wy, nz);
                            else if (nz < 0 && nzChunk != null) nbr = nzChunk.getVisual(nx, wy, 15);
                            else if (nz >= dimZ && pzChunk != null) nbr = pzChunk.getVisual(nx, wy, 0);
                        }

                        if (faceDir == 1 && ny < 0 && (originY + y) <= -63) {
                            continue;
                        }

                        if (!shouldEmitFace(cur, nbr)) {
                            continue;
                        }

                        final int tileId = cur.tileForFace(faceDir);
                        final int tint = resolveTint(cur, faceDir, tileId, grassRgb, foliageRgb, waterRgb);
                        final int mIdx = v * uSize + u;
                        maskVis[mIdx] = cur;
                        // 打包 64-bit 贪心相等键：tileId (13) | tint (24) | alpha (8) | mat (5) | trans (1) | nonZero (1)
                        maskKey[mIdx] = 1L
                                | ((long) (tileId & 0xFFFF) << 1)
                                | ((long) (tint & 0xFFFFFF) << 17)
                                | ((long) (cur.alphaByte() & 0xFF) << 41)
                                | ((long) (cur.materialByte() & 0x1F) << 49)
                                | (cur.transparentPass() ? (1L << 54) : 0L);
                    }
                }

                // 2D 贪心矩形合并
                for (int v = 0; v < vSize; v++) {
                    for (int u = 0; u < uSize; ) {
                        final int idx = v * uSize + u;
                        final long key = maskKey[idx];
                        if (key == 0L) {
                            u++;
                            continue;
                        }
                        int w = 1;
                        while (u + w < uSize && maskKey[idx + w] == key) {
                            w++;
                        }
                        int h = 1;
                        outer:
                        while (v + h < vSize) {
                            final int rowBase = (v + h) * uSize + u;
                            for (int k = 0; k < w; k++) {
                                if (maskKey[rowBase + k] != key) {
                                    break outer;
                                }
                            }
                            h++;
                        }

                        for (int dv = 0; dv < h; dv++) {
                            Arrays.fill(maskKey, (v + dv) * uSize + u, (v + dv) * uSize + u + w, 0L);
                        }

                        final OrionLodBlockAtlas.BlockVisual vis = maskVis[idx];
                        final int tileId = vis.tileForFace(faceDir);
                        final int tint = (int) ((key >>> 17) & 0xFFFFFFL);
                        final ByteArrayOutputStream out = vis.transparentPass() ? transOut : opaqueOut;
                        emitGreedyQuad(out, faceDir, d, u, v, w, h, scale, tileId, tint, vis.alphaByte(), vis.materialByte());
                        u += w;
                    }
                }
            }
        }

        if (opaqueOut.size() == 0 && transOut.size() == 0) {
            return null;
        }
        return new BuiltMesh(originX, originY, originZ, meshWidth, scale, opaqueOut.toByteArray(), transOut.toByteArray());
    }

    private static boolean shouldEmitFace(
            OrionLodBlockAtlas.BlockVisual cur,
            OrionLodBlockAtlas.BlockVisual nbr
    ) {
        if (nbr.materialByte() == OrionLodBlockAtlas.MAT_AIR) {
            return true;
        }
        if (nbr.occluder()) {
            return false;
        }
        // 水与水之间、相同透明体之间剔除内部面
        if (cur.materialByte() == OrionLodBlockAtlas.MAT_WATER && nbr.materialByte() == OrionLodBlockAtlas.MAT_WATER) {
            return false;
        }
        if (cur.transparentPass() && nbr.transparentPass() && cur.materialByte() == nbr.materialByte()
                && cur.alphaByte() == nbr.alphaByte() && cur.topTile() == nbr.topTile()) {
            return false;
        }
        return true;
    }

    private static int resolveTint(
            OrionLodBlockAtlas.BlockVisual cur,
            int faceDir,
            int tileId,
            int grassRgb,
            int foliageRgb,
            int waterRgb
    ) {
        if (tileId == OrionLodBlockAtlas.NO_TILE) {
            if (cur.tintMode() == OrionLodBlockAtlas.TINT_GRASS) return grassRgb;
            if (cur.tintMode() == OrionLodBlockAtlas.TINT_FOLIAGE) return foliageRgb;
            if (cur.tintMode() == OrionLodBlockAtlas.TINT_WATER) return waterRgb;
            return cur.fallbackRgb();
        }
        if (cur.topTintOnly() && faceDir == 1) {
            return 0xFFFFFF;
        }
        return switch (cur.tintMode()) {
            case OrionLodBlockAtlas.TINT_GRASS -> grassRgb;
            case OrionLodBlockAtlas.TINT_FOLIAGE -> foliageRgb;
            case OrionLodBlockAtlas.TINT_WATER -> waterRgb;
            case OrionLodBlockAtlas.TINT_SPRUCE -> 0x5B865B;
            case OrionLodBlockAtlas.TINT_BIRCH -> 0x80AD5E;
            case OrionLodBlockAtlas.TINT_CHERRY -> 0xFFFFFF;
            default -> 0xFFFFFF;
        };
    }

    private static void emitGreedyQuad(
            ByteArrayOutputStream out,
            int faceDir,
            int d, int u, int v, int w, int h,
            int scale,
            int tileId, int rgb, int alpha, int materialByte
    ) {
        final int u0 = u * scale;
        final int u1 = (u + w) * scale;
        final int v0 = v * scale;
        final int v1 = (v + h) * scale;
        final int dPos = ((faceDir & 1) == 0 ? (d + 1) : d) * scale;

        switch (faceDir) {
            case 0 -> // +Y
                    writeQuad(out, tileId,
                            u0, dPos, v0,
                            u0, dPos, v1,
                            u1, dPos, v1,
                            u1, dPos, v0,
                            tileId, rgb, alpha, materialByte);
            case 1 -> // -Y
                    writeQuad(out, tileId,
                            u0, dPos, v0,
                            u1, dPos, v0,
                            u1, dPos, v1,
                            u0, dPos, v1,
                            tileId, rgb, alpha, materialByte);
            case 2 -> // +X
                    writeQuad(out, tileId,
                            dPos, v0, u0,
                            dPos, v1, u0,
                            dPos, v1, u1,
                            dPos, v0, u1,
                            tileId, rgb, alpha, materialByte);
            case 3 -> // -X
                    writeQuad(out, tileId,
                            dPos, v0, u1,
                            dPos, v1, u1,
                            dPos, v1, u0,
                            dPos, v0, u0,
                            tileId, rgb, alpha, materialByte);
            case 4 -> // +Z
                    writeQuad(out, tileId,
                            u0, v0, dPos,
                            u1, v0, dPos,
                            u1, v1, dPos,
                            u0, v1, dPos,
                            tileId, rgb, alpha, materialByte);
            default -> // -Z
                    writeQuad(out, tileId,
                            u1, v0, dPos,
                            u0, v0, dPos,
                            u0, v1, dPos,
                            u1, v1, dPos,
                            tileId, rgb, alpha, materialByte);
        }
    }

    private static void writeQuad(
            ByteArrayOutputStream out, int unused,
            int x0, int y0, int z0,
            int x1, int y1, int z1,
            int x2, int y2, int z2,
            int x3, int y3, int z3,
            int tileId, int rgb, int alpha, int materialByte
    ) {
        final int atlasU = (tileId >= 0) ? ((tileId % OrionLodBlockAtlas.GRID_TILES) * OrionLodBlockAtlas.TILE_PIXELS) : 0xFFFF;
        final int atlasV = (tileId >= 0) ? ((tileId / OrionLodBlockAtlas.GRID_TILES) * OrionLodBlockAtlas.TILE_PIXELS) : 0xFFFF;
        final int r = (rgb >> 16) & 0xFF;
        final int g = (rgb >> 8) & 0xFF;
        final int b = rgb & 0xFF;
        writeVertex(out, x0, y0, z0, atlasU, atlasV, r, g, b, alpha, materialByte, 255);
        writeVertex(out, x1, y1, z1, atlasU, atlasV, r, g, b, alpha, materialByte, 255);
        writeVertex(out, x2, y2, z2, atlasU, atlasV, r, g, b, alpha, materialByte, 255);
        writeVertex(out, x3, y3, z3, atlasU, atlasV, r, g, b, alpha, materialByte, 255);
    }

    private static void writeVertex(
            ByteArrayOutputStream out,
            int lx, int ly, int lz,
            int atlasU, int atlasV,
            int r, int g, int b, int a,
            int materialByte, int shadeByte
    ) {
        out.write(lx & 0xFF);
        out.write((lx >>> 8) & 0xFF);
        out.write(ly & 0xFF);
        out.write((ly >>> 8) & 0xFF);
        out.write(lz & 0xFF);
        out.write((lz >>> 8) & 0xFF);
        out.write(atlasU & 0xFF);
        out.write((atlasU >>> 8) & 0xFF);
        out.write(atlasV & 0xFF);
        out.write((atlasV >>> 8) & 0xFF);
        out.write(r & 0xFF);
        out.write(g & 0xFF);
        out.write(b & 0xFF);
        out.write(a & 0xFF);
        out.write(materialByte & 0xFF);
        out.write(shadeByte & 0xFF);
    }

    private static int biomeGrassColor(String biomeName) {
        if (biomeName == null) return 0x79C05A;
        if (biomeName.contains("desert") || biomeName.contains("badlands") || biomeName.contains("savanna")) return 0xBFB755;
        if (biomeName.contains("swamp") || biomeName.contains("mangrove")) return 0x6A7039;
        if (biomeName.contains("pale_garden")) return 0x778272;
        if (biomeName.contains("taiga") || biomeName.contains("snow") || biomeName.contains("frozen") || biomeName.contains("grove")) return 0x80B497;
        if (biomeName.contains("windswept") || biomeName.contains("stony")) return 0x8AB689;
        if (biomeName.contains("jungle")) return 0x59C93C;
        if (biomeName.contains("dark_forest")) return 0x507A32;
        if (biomeName.contains("meadow")) return 0x83BB6D;
        if (biomeName.contains("birch")) return 0x88BB67;
        if (biomeName.contains("cherry")) return 0xB6DB61;
        if (biomeName.contains("plains")) return 0x91BD59;
        if (biomeName.contains("forest")) return 0x79C05A;
        return 0x79C05A;
    }

    private static int biomeFoliageColor(String biomeName) {
        if (biomeName == null) return 0x59AE30;
        if (biomeName.contains("desert") || biomeName.contains("badlands") || biomeName.contains("savanna")) return 0xAEA42A;
        if (biomeName.contains("swamp") || biomeName.contains("mangrove")) return 0x6A7039;
        if (biomeName.contains("pale_garden")) return 0x878D76;
        if (biomeName.contains("taiga") || biomeName.contains("snow")) return 0x60A17B;
        if (biomeName.contains("windswept") || biomeName.contains("stony")) return 0x6DA36B;
        if (biomeName.contains("jungle")) return 0x30BB0B;
        if (biomeName.contains("dark_forest")) return 0x507A32;
        if (biomeName.contains("meadow")) return 0x63A948;
        if (biomeName.contains("birch")) return 0x6BA941;
        if (biomeName.contains("plains")) return 0x77AB2F;
        if (biomeName.contains("forest")) return 0x59AE30;
        return 0x59AE30;
    }

    private static int biomeWaterColor(String biomeName) {
        if (biomeName == null) return 0x3F76E4;
        if (biomeName.contains("swamp") || biomeName.contains("mangrove")) return 0x617B64;
        if (biomeName.contains("warm_ocean")) return 0x43D5EE;
        if (biomeName.contains("lukewarm_ocean")) return 0x45ADF2;
        if (biomeName.contains("cold_ocean")) return 0x3D57D6;
        if (biomeName.contains("frozen")) return 0x3938C9;
        return 0x3F76E4;
    }

    // =========================================================================
    // Phase 1: 8-Byte OrionLodQuad 统一 5 级 3D / 表面网格构建
    // =========================================================================

    public record ColumnQuadMesh(
            int[] sliceTys,
            int[] opaqueCounts,
            int[] waterCounts,
            byte[] quadBytes
    ) {
        public static final ColumnQuadMesh EMPTY =
                new ColumnQuadMesh(new int[0], new int[0], new int[0], new byte[0]);
    }

    private static int mapMatIdForShader(OrionLodBlockAtlas.BlockVisual vis) {
        final int mb = vis.materialByte();
        if (mb == OrionLodBlockAtlas.MAT_WATER) return 1;
        if (mb == OrionLodBlockAtlas.MAT_LEAVES) return 2;
        if (mb == OrionLodBlockAtlas.MAT_LAVA || mb == OrionLodBlockAtlas.MAT_EMISSIVE) return 4;
        if (vis.transparentPass()) return 3;
        return 0;
    }

    private static int toShaderFaceDir(int mesherFaceDir) {
        return switch (mesherFaceDir) {
            case 0 -> 2; // +Y
            case 1 -> 3; // -Y
            case 2 -> 0; // +X
            case 3 -> 1; // -X
            case 4 -> 4; // +Z
            default -> 5; // -Z
        };
    }

    private static final int[] HORIZON_DX = {1, -1, 0, 0, 1, 1, -1, -1};
    private static final int[] HORIZON_DZ = {0, 0, 1, -1, 1, -1, 1, -1};
    private static final float[] HORIZON_DIAG = {1.0f, 1.0f, 1.0f, 1.0f, 1.4142135f, 1.4142135f, 1.4142135f, 1.4142135f};
    private static final int[] HORIZON_RADII = {1, 3, 6};

    private static int computeHorizonSkyAo4(int[] skyHorizonY, int lx, int lz, int worldY, int xzStep, int faceDir) {
        if (faceDir == 1) {
            return 8;
        }
        if (skyHorizonY == null) {
            return 15;
        }
        final int nrmX = (faceDir == 2) ? 1 : (faceDir == 3 ? -1 : 0);
        final int nrmZ = (faceDir == 4) ? 1 : (faceDir == 5 ? -1 : 0);
        float occSum = 0.0f;
        float wSum = 0.0f;
        final int refY = worldY + 1;
        for (int dir = 0; dir < 8; dir++) {
            final int dx = HORIZON_DX[dir];
            final int dz = HORIZON_DZ[dir];
            float maxSlope = 0.0f;
            final float stepScale = xzStep * HORIZON_DIAG[dir];
            for (int ri = 0; ri < 3; ri++) {
                final int r = HORIZON_RADII[ri];
                final int nx = lx + dx * r;
                final int nz = lz + dz * r;
                if (nx < 0 || nx >= 32 || nz < 0 || nz >= 32) {
                    break;
                }
                final int dh = skyHorizonY[(nz << 5) | nx] - refY;
                if (dh > 0) {
                    final float slope = dh / (r * stepScale);
                    if (slope > maxSlope) {
                        maxSlope = slope;
                    }
                }
            }
            final float dirOcc = (maxSlope > 0.0f) ? (maxSlope / (maxSlope + 0.85f)) : 0.0f;
            float w = 1.0f;
            if (faceDir >= 2) {
                final int align = dx * nrmX + dz * nrmZ;
                w = (align > 0) ? 1.35f : ((align < 0) ? 0.35f : 0.90f);
            }
            occSum += dirOcc * w;
            wSum += w;
        }
        final float occ = (wSum > 0.0f) ? (occSum / wSum) : 0.0f;
        if (occ < 0.12f) return 15;
        if (occ < 0.30f) return 12;
        if (occ < 0.50f) return 9;
        return 5;
    }

    private static void writeQuad8B(
            ByteArrayOutputStream out,
            int lx, int ly, int lz,
            int gw, int gh,
            int shaderFaceDir, int skyAo4,
            int tileId, int rgb24, int matId, int aux4, boolean doubleSided
    ) {
        final int w0 = (lx & 31)
                | ((ly & 31) << 5)
                | ((lz & 31) << 10)
                | (((gw - 1) & 31) << 15)
                | (((gh - 1) & 31) << 20)
                | ((shaderFaceDir & 7) << 25)
                | ((skyAo4 & 15) << 28);

        final int safeTile = (tileId >= 0 && tileId < 4095) ? tileId : 4095;
        final int r4 = Math.min(15, (((rgb24 >> 16) & 0xFF) * 15 + 127) / 255);
        final int g4 = Math.min(15, (((rgb24 >> 8) & 0xFF) * 15 + 127) / 255);
        final int b4 = Math.min(15, ((rgb24 & 0xFF) * 15 + 127) / 255);
        final int w1 = (safeTile & 0xFFF)
                | (r4 << 12)
                | (g4 << 16)
                | (b4 << 20)
                | ((matId & 7) << 24)
                | ((aux4 & 15) << 27)
                | (doubleSided ? (1 << 31) : 0);

        out.write(w0 & 0xFF);
        out.write((w0 >>> 8) & 0xFF);
        out.write((w0 >>> 16) & 0xFF);
        out.write((w0 >>> 24) & 0xFF);
        out.write(w1 & 0xFF);
        out.write((w1 >>> 8) & 0xFF);
        out.write((w1 >>> 16) & 0xFF);
        out.write((w1 >>> 24) & 0xFF);
    }

    public static final class MesherScratch {
        int[] foundationHalo; // chunk tops with one neighbour on each side
        final OrionLodBlockAtlas.BlockVisual[] grid = new OrionLodBlockAtlas.BlockVisual[32 * 32 * 32];
        final byte[] gridLight = new byte[32 * 32 * 32];
        final byte[] gridLightColor = new byte[32 * 32 * 32];
        final byte[] gridLightColorTmp = new byte[32 * 32 * 32];
        final OrionLodBlockAtlas.BlockVisual[] maskVis = new OrionLodBlockAtlas.BlockVisual[32 * 32];
        final long[] maskKey = new long[32 * 32];
        final ByteArrayOutputStream opaOut = new ByteArrayOutputStream(8192);
        final ByteArrayOutputStream watOut = new ByteArrayOutputStream(2048);
        final ByteArrayOutputStream allQuads = new ByteArrayOutputStream(32768);
        final OrionLodBrickBuilder.Collector brickCollector = new OrionLodBrickBuilder.Collector();
        boolean buildBricks = false;
        boolean skipQuads = false;
    }

    public static ColumnQuadMesh mesh3DColumnQuads(
            int xzStep, int yStep,
            Chunk3DData[] chunks, int chunksPerSide,
            boolean isFlat, int flatTopY, int flatRgb, int flatMatId,
            int[] fallbackSurfY32, int[] fallbackRgb32, int[] fallbackTile32,
            MesherScratch scratch
    ) {
        return mesh3DColumnQuads(
                0, 63, xzStep, yStep, chunks, chunksPerSide,
                isFlat, flatTopY, flatRgb, flatMatId,
                fallbackSurfY32, null, null, null, null, null, null,
                0x79C05A, 0x59AE30, 0x3F76E4, scratch
        );
    }

    public static ColumnQuadMesh mesh3DColumnQuads(
            int dimKind, int xzStep, int yStep,
            Chunk3DData[] chunks, int chunksPerSide,
            boolean isFlat, int flatTopY, int flatRgb, int flatMatId,
            int[] fallbackSurfY32,
            OrionLodBlockAtlas.BlockVisual[] fallbackSurfVis32,
            int[] fallbackTrunkTopY32,
            OrionLodBlockAtlas.BlockVisual[] fallbackTrunkVis32,
            int[] fallbackCanopyMinY32,
            int[] fallbackCanopyMaxY32,
            OrionLodBlockAtlas.BlockVisual[] fallbackCanopyVis32,
            int fallbackGrassRgb, int fallbackFoliageRgb, int fallbackWaterRgb,
            MesherScratch scratch
    ) {
        return mesh3DColumnQuads(
                dimKind, 63, xzStep, yStep, chunks, chunksPerSide,
                isFlat, flatTopY, flatRgb, flatMatId,
                fallbackSurfY32, fallbackSurfVis32,
                fallbackTrunkTopY32, fallbackTrunkVis32,
                fallbackCanopyMinY32, fallbackCanopyMaxY32, fallbackCanopyVis32,
                fallbackGrassRgb, fallbackFoliageRgb, fallbackWaterRgb, scratch
        );
    }

    public static ColumnQuadMesh mesh3DColumnQuads(
            int dimKind, int seaLevel, int xzStep, int yStep,
            Chunk3DData[] chunks, int chunksPerSide,
            boolean isFlat, int flatTopY, int flatRgb, int flatMatId,
            int[] fallbackSurfY32,
            OrionLodBlockAtlas.BlockVisual[] fallbackSurfVis32,
            int[] fallbackTrunkTopY32,
            OrionLodBlockAtlas.BlockVisual[] fallbackTrunkVis32,
            int[] fallbackCanopyMinY32,
            int[] fallbackCanopyMaxY32,
            OrionLodBlockAtlas.BlockVisual[] fallbackCanopyVis32,
            int fallbackGrassRgb, int fallbackFoliageRgb, int fallbackWaterRgb,
            MesherScratch scratch
    ) {
        return mesh3DColumnQuads(
                dimKind, seaLevel, xzStep, yStep, chunks, chunksPerSide,
                isFlat, flatTopY, flatRgb, flatMatId,
                fallbackSurfY32, fallbackSurfVis32,
                fallbackTrunkTopY32, fallbackTrunkVis32,
                fallbackCanopyMinY32, fallbackCanopyMaxY32, fallbackCanopyVis32,
                fallbackGrassRgb, fallbackFoliageRgb, fallbackWaterRgb,
                null, null, null, scratch
        );
    }

    public static ColumnQuadMesh mesh3DColumnQuads(
            int dimKind, int seaLevel, int xzStep, int yStep,
            Chunk3DData[] chunks, int chunksPerSide,
            boolean isFlat, int flatTopY, int flatRgb, int flatMatId,
            int[] fallbackSurfY32,
            OrionLodBlockAtlas.BlockVisual[] fallbackSurfVis32,
            int[] fallbackTrunkTopY32,
            OrionLodBlockAtlas.BlockVisual[] fallbackTrunkVis32,
            int[] fallbackCanopyMinY32,
            int[] fallbackCanopyMaxY32,
            OrionLodBlockAtlas.BlockVisual[] fallbackCanopyVis32,
            int fallbackGrassRgb, int fallbackFoliageRgb, int fallbackWaterRgb,
            int[] fallbackGrassRgb32, int[] fallbackFoliageRgb32, int[] fallbackWaterRgb32,
            MesherScratch scratch
    ) {
        final int dim = 32;
        final boolean flatValid = isFlat && flatTopY > -32000;
        final OrionLodBlockAtlas.BlockVisual flatVis = flatValid
                ? ((flatMatId == OrionLodBlockAtlas.MAT_WATER)
                        ? OrionLodBlockAtlas.resolve("minecraft:water")
                        : OrionLodBlockAtlas.resolve("minecraft:grass_block"))
                : OrionLodBlockAtlas.BlockVisual.AIR;
        final OrionLodBlockAtlas.BlockVisual defaultGrassVis = OrionLodBlockAtlas.resolve("minecraft:grass_block");

        int minY = Integer.MAX_VALUE;
        int maxY = Integer.MIN_VALUE;
        int grassRgb = flatValid ? flatRgb : fallbackGrassRgb;
        int foliageRgb = fallbackFoliageRgb;
        int waterRgb = fallbackWaterRgb;
        boolean anyChunk = false;

        for (Chunk3DData c : chunks) {
            if (c != null) {
                anyChunk = true;
                minY = Math.min(minY, c.minActiveY());
                maxY = Math.max(maxY, c.maxActiveY());
                grassRgb = c.grassRgb;
                foliageRgb = c.foliageRgb;
                waterRgb = c.waterRgb;
            }
        }
        if (flatValid) {
            minY = Math.min(minY, flatTopY - yStep);
            maxY = Math.max(maxY, flatTopY - 1);
        } else if (fallbackSurfY32 != null) {
            for (int i = 0; i < fallbackSurfY32.length; i++) {
                final int sy = fallbackSurfY32[i];
                if (sy > -32000) {
                    minY = Math.min(minY, sy - 6);
                    maxY = Math.max(maxY, sy);
                }
                if (fallbackTrunkTopY32 != null && fallbackTrunkTopY32[i] > maxY) {
                    maxY = fallbackTrunkTopY32[i];
                }
                if (fallbackCanopyMaxY32 != null && fallbackCanopyMaxY32[i] > maxY) {
                    maxY = fallbackCanopyMaxY32[i];
                }
            }
        }
        if (!anyChunk && !flatValid && (fallbackSurfY32 == null || maxY < minY)) {
            return ColumnQuadMesh.EMPTY;
        }
        if (maxY < minY) {
            return ColumnQuadMesh.EMPTY;
        }

        // 深层封闭洞穴剔除（仿 Voxy）：仅保留每列最高不透明地表及其 4 邻域最低值 -5 格以上，
        // 彻底消去地下 y=-64..地表的隐蔽洞穴网格（Quad 数直降 70%~85%）。
        int[] minVisibleY = null;
        int[] skyHorizonY = null;
        if (scratch != null && scratch.foundationHalo != null && anyChunk && isFlat) {
            int[] h = scratch.foundationHalo;
            int stride = chunksPerSide + 2;
            minVisibleY = new int[dim * dim];
            int lowest = maxY;
            for (int z = 0; z < dim; z++) for (int x = 0; x < dim; x++) {
                int wx = x * xzStep, wz = z * xzStep;
                int i = (1 + (wz >> 4)) * stride + 1 + (wx >> 4);
                int lo = h[i];
                if ((wx & 15) == 0) lo = Math.min(lo, h[i-1]);
                if ((wx & 15) + xzStep >= 16) lo = Math.min(lo, h[i+1]);
                if ((wz & 15) == 0) lo = Math.min(lo, h[i-stride]);
                if ((wz & 15) + xzStep >= 16) lo = Math.min(lo, h[i+stride]);
                minVisibleY[z * dim + x] = lo - 5;
                lowest = Math.min(lowest, lo - 5);
            }
            minY = Math.max(minY, lowest);
        } else if (dimKind == 0 && anyChunk && !isFlat) {
            final int[] groundY = new int[1024];
            Arrays.fill(groundY, minY);
            for (int lz = 0; lz < dim; lz++) {
                final int wz = lz * xzStep;
                final int czRel = wz >> 4;
                final int localZ = wz & 15;
                for (int lx = 0; lx < dim; lx++) {
                    final int wx = lx * xzStep;
                    final int cxRel = wx >> 4;
                    final int localX = wx & 15;
                    final int cellIdx = (lz << 5) | lx;
                    final Chunk3DData src = chunks[czRel * chunksPerSide + cxRel];
                    if (src != null) {
                        final int cTop = Math.min(maxY, src.maxActiveY());
                        final int cBot = Math.max(minY, src.minActiveY());
                        int minFoundY = cTop;
                        final int subStep = Math.max(1, xzStep >> 1);
                        for (int sz = 0; sz < xzStep; sz += subStep) {
                            for (int sx = 0; sx < xzStep; sx += subStep) {
                                int foundY = cBot;
                                for (int wy = cTop; wy >= cBot; wy--) {
                                    final OrionLodBlockAtlas.BlockVisual v = src.getVisual(
                                            Math.min(15, localX + sx), wy, Math.min(15, localZ + sz));
                                    final int mb = v.materialByte();
                                    if (mb != OrionLodBlockAtlas.MAT_AIR
                                            && mb != OrionLodBlockAtlas.MAT_LEAVES
                                            && mb != OrionLodBlockAtlas.MAT_WATER
                                            && !v.transparentPass()) {
                                        foundY = wy;
                                        break;
                                    }
                                }
                                if (foundY < minFoundY) {
                                    minFoundY = foundY;
                                }
                            }
                        }
                        groundY[cellIdx] = minFoundY;
                    } else if (fallbackSurfY32 != null && fallbackSurfY32[cellIdx] > -32000) {
                        groundY[cellIdx] = fallbackSurfY32[cellIdx];
                    }
                }
            }
            minVisibleY = new int[1024];
            skyHorizonY = groundY;
            final int caveCullCap = seaLevel - 8;
            for (int lz = 0; lz < dim; lz++) {
                for (int lx = 0; lx < dim; lx++) {
                    final int idx = (lz << 5) | lx;
                    int lo = groundY[idx];
                    if (lx > 0) lo = Math.min(lo, groundY[idx - 1]);
                    if (lx + 1 < dim) lo = Math.min(lo, groundY[idx + 1]);
                    if (lz > 0) lo = Math.min(lo, groundY[idx - dim]);
                    if (lz + 1 < dim) lo = Math.min(lo, groundY[idx + dim]);
                    minVisibleY[idx] = Math.min(lo - 5, caveCullCap);
                }
            }
            int globalVisMin = maxY;
            for (int v : minVisibleY) {
                if (v < globalVisMin) globalVisMin = v;
            }
            if (globalVisMin > minY) {
                minY = globalVisMin;
            }
        } else if (dimKind == 0 && !isFlat && fallbackSurfY32 != null) {
            // 程序化 L1 同样构建地表+树冠天际线高度，使悬崖底与树冠下获得真实 Sky AO（而非全图 1.0）
            final int[] procHorizon = new int[1024];
            for (int i = 0; i < 1024; i++) {
                int hy = fallbackSurfY32[i];
                if (fallbackCanopyMaxY32 != null && fallbackCanopyVis32 != null && fallbackCanopyVis32[i] != null) {
                    hy = Math.max(hy, fallbackCanopyMaxY32[i]);
                }
                procHorizon[i] = (hy > -32000) ? hy : minY;
            }
            skyHorizonY = procHorizon;
        }

        final int sliceSpan = dim * yStep;
        final int minTy = Math.floorDiv(minY, sliceSpan);
        final int maxTy = Math.floorDiv(maxY, sliceSpan);

        final List<Integer> sliceTys = new ArrayList<>(8);
        final List<Integer> sliceOpa = new ArrayList<>(8);
        final List<Integer> sliceWat = new ArrayList<>(8);
        final MesherScratch sc = (scratch != null) ? scratch : new MesherScratch();
        sc.allQuads.reset();
        if (sc.buildBricks) {
            sc.brickCollector.reset();
        }
        final ByteArrayOutputStream allQuads = sc.allQuads;

        final OrionLodBlockAtlas.BlockVisual[] grid = sc.grid;
        final byte[] gridLight = sc.gridLight;
        final byte[] gridLightColor = sc.gridLightColor;
        final byte[] gridLightColorTmp = sc.gridLightColorTmp;
        final OrionLodBlockAtlas.BlockVisual[] maskVis = sc.maskVis;
        final long[] maskKey = sc.maskKey;
        final ByteArrayOutputStream opaOut = sc.opaOut;
        final ByteArrayOutputStream watOut = sc.watOut;

        for (int ty = minTy; ty <= maxTy; ty++) {
            final int sliceBaseY = ty * sliceSpan;
            Arrays.fill(grid, OrionLodBlockAtlas.BlockVisual.AIR);
            Arrays.fill(gridLight, (byte) 0);
            Arrays.fill(gridLightColor, (byte) -1);
            boolean sliceHasVoxel = false;
            boolean sliceHasLightColor = false;

            for (int ly = 0; ly < dim; ly++) {
                final int wy0 = sliceBaseY + ly * yStep;
                for (int lz = 0; lz < dim; lz++) {
                    final int wz = lz * xzStep;
                    final int czRel = wz >> 4;
                    final int localZ = wz & 15;
                    for (int lx = 0; lx < dim; lx++) {
                        final int cellIdx = (lz << 5) | lx;
                        if (minVisibleY != null && wy0 < minVisibleY[cellIdx]) {
                            continue;
                        }
                        final int wx = lx * xzStep;
                        final int cxRel = wx >> 4;
                        final int localX = wx & 15;
                        final Chunk3DData src = chunks[czRel * chunksPerSide + cxRel];
                        OrionLodBlockAtlas.BlockVisual best = OrionLodBlockAtlas.BlockVisual.AIR;
                        int maxBL = 0;

                        if (src != null) {
                            int bestPri = 0;
                            for (int dy = yStep - 1; dy >= 0; dy--) {
                                final int subStep = Math.max(1, xzStep >> 1);
                                for (int dz = 0; dz < xzStep; dz += subStep) {
                                    for (int dx = 0; dx < xzStep; dx += subStep) {
                                        final int sx = Math.min(15, localX + dx);
                                        final int sz = Math.min(15, localZ + dz);
                                        final int sy = wy0 + dy;
                                        final int bl = src.getBlockLight(sx, sy, sz);
                                        if (bl > maxBL) {
                                            maxBL = bl;
                                        }
                                        final OrionLodBlockAtlas.BlockVisual v = src.getVisual(sx, sy, sz);
                                        final int pri = cellPriority(v);
                                        if (pri > bestPri) {
                                            best = v;
                                            bestPri = pri;
                                        }
                                    }
                                }
                            }
                            if (best.transparentPass() && best.materialByte() != OrionLodBlockAtlas.MAT_WATER) {
                                for (int d = 1; d <= 3; d++) {
                                    if (localX - d >= 0) {
                                        maxBL = Math.max(maxBL, src.getBlockLight(localX - d, wy0, localZ));
                                        maxBL = Math.max(maxBL, src.getBlockLight(localX - d, wy0 + 1, localZ));
                                    }
                                    if (localX + d < 16) {
                                        maxBL = Math.max(maxBL, src.getBlockLight(localX + d, wy0, localZ));
                                        maxBL = Math.max(maxBL, src.getBlockLight(localX + d, wy0 + 1, localZ));
                                    }
                                    if (localZ - d >= 0) {
                                        maxBL = Math.max(maxBL, src.getBlockLight(localX, wy0, localZ - d));
                                        maxBL = Math.max(maxBL, src.getBlockLight(localX, wy0 + 1, localZ - d));
                                    }
                                    if (localZ + d < 16) {
                                        maxBL = Math.max(maxBL, src.getBlockLight(localX, wy0, localZ + d));
                                        maxBL = Math.max(maxBL, src.getBlockLight(localX, wy0 + 1, localZ + d));
                                    }
                                }
                            }
                        } else if (flatValid) {
                            if (wy0 <= flatTopY - 1 && wy0 + yStep > flatTopY - 1) {
                                best = flatVis;
                            }
                        } else if (fallbackSurfY32 != null) {
                            final int sy = fallbackSurfY32[cellIdx];
                            if (sy > -32000) {
                                if (fallbackCanopyVis32 != null && fallbackCanopyVis32[cellIdx] != null
                                        && wy0 >= fallbackCanopyMinY32[cellIdx]
                                        && wy0 <= fallbackCanopyMaxY32[cellIdx]) {
                                    best = fallbackCanopyVis32[cellIdx];
                                } else if (fallbackTrunkVis32 != null && fallbackTrunkVis32[cellIdx] != null
                                        && wy0 > sy && wy0 <= fallbackTrunkTopY32[cellIdx]) {
                                    best = fallbackTrunkVis32[cellIdx];
                                } else if (wy0 <= sy && wy0 + yStep > sy - 4) {
                                    final OrionLodBlockAtlas.BlockVisual sv = (fallbackSurfVis32 != null && fallbackSurfVis32[cellIdx] != null)
                                            ? fallbackSurfVis32[cellIdx] : defaultGrassVis;
                                    if (sv.materialByte() != OrionLodBlockAtlas.MAT_WATER || wy0 == sy) {
                                        best = sv;
                                    }
                                }
                            }
                        }

                        final int gIdx = (ly * dim + lz) * dim + lx;
                        if (best.materialByte() == OrionLodBlockAtlas.MAT_EMISSIVE
                                || best.materialByte() == OrionLodBlockAtlas.MAT_LAVA) {
                            maxBL = 15;
                        }
                        gridLight[gIdx] = (byte) maxBL;
                        if (best.lightColorFamily() >= 0) {
                            gridLightColor[gIdx] = (byte) best.lightColorFamily();
                            sliceHasLightColor = true;
                        }
                        if (best.materialByte() != OrionLodBlockAtlas.MAT_AIR) {
                            grid[gIdx] = best;
                            sliceHasVoxel = true;
                        }
                    }
                }
            }

            if (!sliceHasVoxel) {
                continue;
            }

            if (sliceHasLightColor) {
                for (int pass = 0; pass < 3; pass++) {
                    System.arraycopy(gridLightColor, 0, gridLightColorTmp, 0, 32 * 32 * 32);
                    boolean changed = false;
                    for (int ly = 0; ly < dim; ly++) {
                        for (int lz = 0; lz < dim; lz++) {
                            for (int lx = 0; lx < dim; lx++) {
                                final int gIdx = (ly * dim + lz) * dim + lx;
                                if (gridLightColor[gIdx] >= 0 || (gridLight[gIdx] & 15) < 4) {
                                    continue;
                                }
                                byte found = -1;
                                if (lx + 1 < dim && gridLightColor[gIdx + 1] >= 0) found = gridLightColor[gIdx + 1];
                                else if (lx > 0 && gridLightColor[gIdx - 1] >= 0) found = gridLightColor[gIdx - 1];
                                else if (lz + 1 < dim && gridLightColor[gIdx + dim] >= 0) found = gridLightColor[gIdx + dim];
                                else if (lz > 0 && gridLightColor[gIdx - dim] >= 0) found = gridLightColor[gIdx - dim];
                                else if (ly + 1 < dim && gridLightColor[gIdx + dim * dim] >= 0) found = gridLightColor[gIdx + dim * dim];
                                else if (ly > 0 && gridLightColor[gIdx - dim * dim] >= 0) found = gridLightColor[gIdx - dim * dim];
                                if (found >= 0) {
                                    gridLightColorTmp[gIdx] = found;
                                    changed = true;
                                }
                            }
                        }
                    }
                    System.arraycopy(gridLightColorTmp, 0, gridLightColor, 0, 32 * 32 * 32);
                    if (!changed) break;
                }
            }

            if (sc.buildBricks) {
                sc.brickCollector.collect3DSlice(
                        sliceBaseY, xzStep, yStep, seaLevel,
                        grid, gridLight, gridLightColor, skyHorizonY,
                        chunks, chunksPerSide,
                        grassRgb, foliageRgb, waterRgb,
                        fallbackGrassRgb32, fallbackFoliageRgb32, fallbackWaterRgb32
                );
            }
            if (sc.skipQuads) {
                continue;
            }

            opaOut.reset();
            watOut.reset();

            for (int faceDir = 0; faceDir < 6; faceDir++) {
                final int shaderDir = toShaderFaceDir(faceDir);
                final int skyAo4 = switch (faceDir) {
                    case 0, 2, 3, 4, 5 -> 15; // +Y & sides (actual NdotL & sky hemisphere handle shading)
                    default -> 10; // -Y
                };

                for (int d = 0; d < dim; d++) {
                    Arrays.fill(maskKey, 0L);
                    for (int v = 0; v < dim; v++) {
                        for (int u = 0; u < dim; u++) {
                            final int x, y, z, nx, ny, nz;
                            if (faceDir == 0 || faceDir == 1) {
                                x = u; y = d; z = v;
                                nx = u; ny = (faceDir == 0) ? d + 1 : d - 1; nz = v;
                            } else if (faceDir == 2 || faceDir == 3) {
                                x = d; y = v; z = u;
                                nx = (faceDir == 2) ? d + 1 : d - 1; ny = v; nz = u;
                            } else {
                                x = u; y = v; z = d;
                                nx = u; ny = v; nz = (faceDir == 4) ? d + 1 : d - 1;
                            }

                            final OrionLodBlockAtlas.BlockVisual cur = grid[(y * dim + z) * dim + x];
                            if (cur.materialByte() == OrionLodBlockAtlas.MAT_AIR) {
                                continue;
                            }
                            if (faceDir == 1 && ny < 0 && (sliceBaseY + y * yStep) <= -63) {
                                continue;
                            }
                            if (faceDir == 1 && cur.materialByte() == OrionLodBlockAtlas.MAT_WATER) {
                                continue;
                            }

                            OrionLodBlockAtlas.BlockVisual nbr = OrionLodBlockAtlas.BlockVisual.AIR;
                            if (nx >= 0 && nx < dim && ny >= 0 && ny < dim && nz >= 0 && nz < dim) {
                                nbr = grid[(ny * dim + nz) * dim + nx];
                            } else if (cur.materialByte() == OrionLodBlockAtlas.MAT_WATER && faceDir >= 2) {
                                continue;
                            }
                            if (!shouldEmitFace(cur, nbr)) {
                                continue;
                            }

                            final int curIdx = (y * dim + z) * dim + x;
                            final int airL = (nx >= 0 && nx < dim && ny >= 0 && ny < dim && nz >= 0 && nz < dim)
                                    ? (gridLight[(ny * dim + nz) * dim + nx] & 15)
                                    : 0;
                            int faceLight = Math.max(gridLight[curIdx] & 15, airL);
                            if (cur.transparentPass() && cur.materialByte() != OrionLodBlockAtlas.MAT_WATER) {
                                final int bx = x - (nx - x);
                                final int by = y - (ny - y);
                                final int bz = z - (nz - z);
                                if (bx >= 0 && bx < dim && by >= 0 && by < dim && bz >= 0 && bz < dim) {
                                    faceLight = Math.max(faceLight, gridLight[(by * dim + bz) * dim + bx] & 15);
                                }
                            }
                            final int tileId = cur.tileForFace(faceDir);
                            final int cellXRel = (x * xzStep) >> 4;
                            final int cellZRel = (z * xzStep) >> 4;
                            final Chunk3DData cellChunk = (cellXRel >= 0 && cellXRel < chunksPerSide && cellZRel >= 0 && cellZRel < chunksPerSide)
                                    ? chunks[cellZRel * chunksPerSide + cellXRel] : null;
                            final int curMat = mapMatIdForShader(cur);
                            if (faceDir >= 2 && curMat == 0) {
                                final int bx = x - (nx - x);
                                final int bz = z - (nz - z);
                                if (bx >= 0 && bx < dim && bz >= 0 && bz < dim) {
                                    final int inwardLight = gridLight[(y * dim + bz) * dim + bx] & 15;
                                    faceLight = Math.max(faceLight, (inwardLight * 3) >> 2);
                                }
                            }
                            int colorFam = gridLightColor[curIdx];
                            if (colorFam < 0 && nx >= 0 && nx < dim && ny >= 0 && ny < dim && nz >= 0 && nz < dim) {
                                colorFam = gridLightColor[(ny * dim + nz) * dim + nx];
                            }
                            if (colorFam < 0 && cellChunk != null) {
                                colorFam = cellChunk.dominantLightFamily;
                            }
                            if (colorFam < 0 || colorFam >= 7) {
                                colorFam = 0;
                            }
                            final int lightBin;
                            if (curMat == 1) {
                                if (faceDir == 0) {
                                    int wy = y - 1;
                                    int waterVox = 1;
                                    while (wy >= 0 && waterVox < 16
                                            && grid[(wy * dim + z) * dim + x].materialByte() == OrionLodBlockAtlas.MAT_WATER) {
                                        waterVox++;
                                        wy--;
                                    }
                                    final int depthBlocks = (wy < 0)
                                            ? Math.max(waterVox * yStep, 16)
                                            : (waterVox * yStep);
                                    lightBin = (depthBlocks <= 2) ? 1
                                            : ((depthBlocks <= 5) ? 2
                                            : ((depthBlocks <= 9) ? 4
                                            : ((depthBlocks <= 18) ? 8 : 12)));
                                } else {
                                    lightBin = 8;
                                }
                            } else if (curMat == 4) {
                                lightBin = 15;
                            } else if (faceLight >= 10) {
                                lightBin = 8 + colorFam;
                            } else if (faceLight >= 5) {
                                lightBin = 1 + colorFam;
                            } else {
                                lightBin = 0;
                            }

                            final int cellIdx2d = (z << 5) | x;
                            final int cellGrass = (cellChunk != null) ? cellChunk.grassRgb
                                    : ((fallbackGrassRgb32 != null && fallbackGrassRgb32[cellIdx2d] != 0) ? fallbackGrassRgb32[cellIdx2d] : grassRgb);
                            final int cellFoliage = (cellChunk != null) ? cellChunk.foliageRgb
                                    : ((fallbackFoliageRgb32 != null && fallbackFoliageRgb32[cellIdx2d] != 0) ? fallbackFoliageRgb32[cellIdx2d] : foliageRgb);
                            final int cellWater = (cellChunk != null) ? cellChunk.waterRgb
                                    : ((fallbackWaterRgb32 != null && fallbackWaterRgb32[cellIdx2d] != 0) ? fallbackWaterRgb32[cellIdx2d] : waterRgb);
                            final int tint = resolveTint(cur, faceDir, tileId, cellGrass, cellFoliage, cellWater);
                            final int faceSkyAo4 = (curMat == 1 || curMat == 4)
                                    ? 15
                                    : computeHorizonSkyAo4(skyHorizonY, x, z, sliceBaseY + y * yStep, xzStep, faceDir);
                            final int mIdx = v * dim + u;
                            maskVis[mIdx] = cur;
                            maskKey[mIdx] = 1L
                                    | ((long) (tileId & 0xFFFF) << 1)
                                    | ((long) (tint & 0xFFFFFF) << 17)
                                    | ((long) (cur.materialByte() & 0x1F) << 49)
                                    | ((long) (lightBin & 0xF) << 54)
                                    | ((long) (faceSkyAo4 & 0xF) << 58);
                        }
                    }

                    for (int v = 0; v < dim; v++) {
                        for (int u = 0; u < dim; ) {
                            final int idx = v * dim + u;
                            final long key = maskKey[idx];
                            if (key == 0L) {
                                u++;
                                continue;
                            }
                            int w = 1;
                            while (u + w < dim && maskKey[idx + w] == key) w++;
                            int h = 1;
                            outer:
                            while (v + h < dim) {
                                final int rowBase = (v + h) * dim + u;
                                for (int k = 0; k < w; k++) {
                                    if (maskKey[rowBase + k] != key) break outer;
                                }
                                h++;
                            }
                            for (int dv = 0; dv < h; dv++) {
                                Arrays.fill(maskKey, (v + dv) * dim + u, (v + dv) * dim + u + w, 0L);
                            }

                            final OrionLodBlockAtlas.BlockVisual vis = maskVis[idx];
                            final int tileId = vis.tileForFace(faceDir);
                            final int tint = (int) ((key >>> 17) & 0xFFFFFFL);
                            final int lightBin = (int) ((key >>> 54) & 0xFL);
                            final int mergedSkyAo4 = (skyHorizonY != null) ? (int) ((key >>> 58) & 0xFL) : skyAo4;
                            final int matId = mapMatIdForShader(vis);
                            final int aux4 = lightBin;
                            final boolean doubleSided = (matId == 2);
                            final ByteArrayOutputStream out = (matId == 1) ? watOut : opaOut;

                            final int qx, qy, qz;
                            if (faceDir == 0 || faceDir == 1) {
                                qx = u; qy = d; qz = v;
                            } else if (faceDir == 2 || faceDir == 3) {
                                qx = d; qy = v; qz = u;
                            } else {
                                qx = u; qy = v; qz = d;
                            }
                            writeQuad8B(out, qx, qy, qz, w, h, shaderDir, mergedSkyAo4, tileId, tint, matId, aux4, doubleSided);
                            u += w;
                        }
                    }
                }
            }

            final int oCount = opaOut.size() / 8;
            final int wCount = watOut.size() / 8;
            if (oCount > 0 || wCount > 0) {
                sliceTys.add(ty);
                sliceOpa.add(oCount);
                sliceWat.add(wCount);
                allQuads.writeBytes(opaOut.toByteArray());
                allQuads.writeBytes(watOut.toByteArray());
            }
        }

        if (sliceTys.isEmpty()) {
            return ColumnQuadMesh.EMPTY;
        }
        return new ColumnQuadMesh(
                sliceTys.stream().mapToInt(Integer::intValue).toArray(),
                sliceOpa.stream().mapToInt(Integer::intValue).toArray(),
                sliceWat.stream().mapToInt(Integer::intValue).toArray(),
                allQuads.toByteArray()
        );
    }

    public static ColumnQuadMesh meshSurfaceColumnQuads(
            int yStep, int cellStride,
            int[] topY, int[] tileIdArr, int[] rgbArr, byte[] matIdArr, byte[] waterDepth4Arr,
            int[] sideTileIdArr, int[] sideRgbArr
    ) {
        final int sliceDim = 32;
        final int gridDim = sliceDim / Math.max(1, cellStride);
        final Map<Integer, ByteArrayOutputStream> opaByTy = new HashMap<>(4);
        final Map<Integer, ByteArrayOutputStream> watByTy = new HashMap<>(4);

        final long[] topMask = new long[gridDim * gridDim];
        for (int z = 0; z < gridDim; z++) {
            for (int x = 0; x < gridDim; x++) {
                final int idx = z * gridDim + x;
                final int y = topY[idx];
                if (y <= -32000) {
                    continue;
                }
                final int qy = Math.floorDiv(y - 1, yStep);
                final int mat = matIdArr[idx] & 7;
                final int tile = tileIdArr[idx] & 0xFFF;
                final int rgb = rgbArr[idx] & 0xFFFFFF;
                final int wd = waterDepth4Arr[idx] & 15;
                topMask[idx] = 1L
                        | ((long) (qy & 0xFFFF) << 1)
                        | ((long) tile << 17)
                        | ((long) rgb << 29)
                        | ((long) mat << 53)
                        | ((long) wd << 56);
            }
        }

        // 贪心合并水平顶面 (+Y -> shaderFaceDir = 2)
        for (int z = 0; z < gridDim; z++) {
            for (int x = 0; x < gridDim; ) {
                final int idx = z * gridDim + x;
                final long key = topMask[idx];
                if (key == 0L) {
                    x++;
                    continue;
                }
                int w = 1;
                while (x + w < gridDim && topMask[idx + w] == key) w++;
                int h = 1;
                outer:
                while (z + h < gridDim) {
                    final int row = (z + h) * gridDim + x;
                    for (int k = 0; k < w; k++) {
                        if (topMask[row + k] != key) break outer;
                    }
                    h++;
                }
                for (int dz = 0; dz < h; dz++) {
                    Arrays.fill(topMask, (z + dz) * gridDim + x, (z + dz) * gridDim + (x + w), 0L);
                }

                final int qy = (short) ((key >>> 1) & 0xFFFFL);
                final int ty = Math.floorDiv(qy, sliceDim);
                final int ly = qy - ty * sliceDim;
                final int tile = (int) ((key >>> 17) & 0xFFFL);
                final int rgb = (int) ((key >>> 29) & 0xFFFFFFL);
                final int mat = (int) ((key >>> 53) & 7L);
                final int wd = (int) ((key >>> 56) & 15L);
                final ByteArrayOutputStream out = (mat == 1 ? watByTy : opaByTy)
                        .computeIfAbsent(ty, k -> new ByteArrayOutputStream(1024));
                writeQuad8B(out, x * cellStride, ly, z * cellStride,
                        w * cellStride, h * cellStride,
                        2, 15, tile == 4095 ? -1 : tile, rgb, mat, wd, false);
                x += w;
            }
        }

        // 悬崖侧墙与边界裙边
        final int[] dxArr = {1, -1, 0, 0};
        final int[] dzArr = {0, 0, 1, -1};
        final int[] sFaceArr = {0, 1, 4, 5};
        final int[] aoArr = {15, 15, 15, 15};

        for (int z = 0; z < gridDim; z++) {
            for (int x = 0; x < gridDim; x++) {
                final int idx = z * gridDim + x;
                final int top = topY[idx];
                if (top <= -32000 || matIdArr[idx] == 1) continue;
                final int qTop = Math.floorDiv(top - 1, yStep);
                final int sTile = sideTileIdArr[idx];
                final int sRgb = sideRgbArr[idx];
                final int sMat = (matIdArr[idx] == 4) ? 4 : 0;

                for (int d = 0; d < 4; d++) {
                    final int nx = x + dxArr[d];
                    final int nz = z + dzArr[d];
                    final int qBot;
                    if (nx < 0 || nx >= gridDim || nz < 0 || nz >= gridDim) {
                        qBot = qTop - 2; // 边界 2-step 裙边封缝
                    } else {
                        final int nTop = topY[nz * gridDim + nx];
                        if (nTop <= -32000) {
                            qBot = qTop - 4;
                        } else {
                            final int qN = Math.floorDiv(nTop - 1, yStep);
                            if (qTop <= qN) continue;
                            qBot = qN;
                        }
                    }

                    final int lx = (d == 0) ? (x * cellStride + cellStride - 1) : (x * cellStride);
                    final int lz = (d == 2) ? (z * cellStride + cellStride - 1) : (z * cellStride);
                    int curBot = qBot;
                    while (curBot <= qTop) {
                        final int ty = Math.floorDiv(curBot, sliceDim);
                        final int sliceTop = (ty + 1) * sliceDim - 1;
                        final int segTop = Math.min(qTop, sliceTop);
                        final int ly = curBot - ty * sliceDim;
                        final int gh = segTop - curBot + 1;
                        final ByteArrayOutputStream out = opaByTy
                                .computeIfAbsent(ty, k -> new ByteArrayOutputStream(1024));
                        final int sideLight = sMat == 4 ? 15 : (waterDepth4Arr[idx] & 15);
                        writeQuad8B(out, lx, ly, lz, cellStride, gh, sFaceArr[d], aoArr[d], sTile, sRgb, sMat, sideLight, false);
                        curBot = segTop + 1;
                    }
                }
            }
        }

        final List<Integer> tys = new ArrayList<>(opaByTy.keySet());
        for (Integer ty : watByTy.keySet()) {
            if (!opaByTy.containsKey(ty)) tys.add(ty);
        }
        if (tys.isEmpty()) {
            return ColumnQuadMesh.EMPTY;
        }
        tys.sort(Integer::compareTo);

        final int sc = tys.size();
        final int[] tyArr = new int[sc];
        final int[] opaArr = new int[sc];
        final int[] watArr = new int[sc];
        final ByteArrayOutputStream allQuads = new ByteArrayOutputStream(4096);

        for (int i = 0; i < sc; i++) {
            final int ty = tys.get(i);
            tyArr[i] = ty;
            final ByteArrayOutputStream o = opaByTy.get(ty);
            final ByteArrayOutputStream w = watByTy.get(ty);
            if (o != null) {
                opaArr[i] = o.size() / 8;
                allQuads.writeBytes(o.toByteArray());
            }
            if (w != null) {
                watArr[i] = w.size() / 8;
                allQuads.writeBytes(w.toByteArray());
            }
        }
        return new ColumnQuadMesh(tyArr, opaArr, watArr, allQuads.toByteArray());
    }
}
