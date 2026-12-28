// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.lod;

import net.minecraft.nbt.CompoundTag;
import net.minecraft.nbt.ListTag;
import net.minecraft.server.level.ChunkMap;
import net.minecraft.world.level.ChunkPos;

import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.List;
import java.util.Optional;

/**
 * 后台线程专用的只读 Anvil (.mca) 区块 NBT 解码器。
 * <p>仅通过 {@link ChunkMap#read(ChunkPos)} 读取磁盘已经保存的区块，
 * <b>绝不</b>触发新区块生成、世界加载或服务端 Tick，用于让远景 LOD 100% 忠实于
 * 存档磁盘中的真实地形（海面、建筑、人工改造地形、旧版本地形），防止种子预测造出假山。</p>
 */
public final class OrionMcaChunkDecoder {

    private static final int KIND_AIR = 0;
    private static final int KIND_SOLID = 1;
    private static final int KIND_WATER = 2;
    private static final int KIND_LAVA = 3;
    private static final int KIND_LEAVES = 4;
    private static final int KIND_SNOW_ICE = 5;
    private static final int KIND_EMISSIVE = 6;
    private static final int KIND_GLASS = 7;
    // Internal facade sample only. The brick encoder keeps the existing material layout.
    static final int FACADE_GLASS = 1 << 24;

    private OrionMcaChunkDecoder() {
    }

    public static final class DecodedChunk implements OrionLodVertical.Source {
        final List<DecodedSection> sectionsDesc; // 按 secY 从高到低排列
        final int dimKind;
        final int dominantLightFamily;
        volatile int[] topY256;
        volatile byte[] water256;
        volatile byte[] maxLight256;
        private byte[] nightFlux256;

        DecodedChunk(List<DecodedSection> sectionsDesc, int dimKind, int dominantLightFamily) {
            this.sectionsDesc = sectionsDesc;
            this.dimKind = dimKind;
            this.dominantLightFamily = dominantLightFamily;
        }

        // Each 4/8/16-wide surface cell lies entirely within one 16-wide chunk.
        // Probe from exposed edges inward, avoiding roof tint on every storey.
        int facadeSample(int x, int z, int span, int y, int faces) {
            for (int i = 0; i < sectionsDesc.size(); i++) {
                DecodedSection section = sectionsDesc.get(i);
                int localY = y - section.baseY;
                if (localY < 0) continue;
                if (localY >= 16 || section.allAir) break;
                int r = 0, g = 0, b = 0, count = 0, glass = 0;
                for (int face = 0; face < 4; face++) {
                    if ((faces & (1 << face)) == 0) continue;
                    for (int u = span / 4; u < span; u += span / 2) {
                        for (int depth = 0; depth < span / 2; depth++) {
                            int v = (face & 1) == 0 ? depth : span - 1 - depth;
                            PaletteEntry e = section.sample(x + (face < 2 ? v : u), localY,
                                                           z + (face < 2 ? u : v));
                            if (e == null || e.kind == KIND_AIR) continue;
                            if (e.kind == KIND_SOLID || e.kind == KIND_GLASS) {
                                if (e.kind == KIND_GLASS) glass++;
                                r += (e.rgb >> 16) & 255;
                                g += (e.rgb >> 8) & 255;
                                b += e.rgb & 255;
                                count++;
                            }
                            break;
                        }
                    }
                }
                if (count > 0) {
                    // Two rays per exposed side. Require a majority including missed rays.
                    int tag = glass > Integer.bitCount(faces) ? FACADE_GLASS : 0;
                    return tag | ((r / count) << 16) | ((g / count) << 8) | (b / count);
                }
                break;
            }
            return -1;
        }

        public int dominantLightFamily() {
            return dominantLightFamily;
        }

        @Override
        public int row(int x, int z, int span, int y) {
            // Test the entire decoded footprint. A single pier or wall is
            // sufficient to keep a support at this horizontal resolution.
            for (int i = 0; i < sectionsDesc.size(); ++i) {
                DecodedSection sec = sectionsDesc.get(i);
                int ly = y - sec.baseY;
                if (ly < 0) continue;
                if (ly >= 16 || sec.allAir) break;
                for (int dz = z; dz < z + span; ++dz) {
                    for (int dx = x; dx < x + span; ++dx) {
                        PaletteEntry e = sec.sample(dx, ly, dz);
                        if (e == null || e.kind == KIND_AIR) continue;
                        int mat = switch (e.kind) {
                            case KIND_WATER -> 1;
                            case KIND_LEAVES -> 2;
                            case KIND_GLASS -> 3;
                            case KIND_EMISSIVE, KIND_LAVA -> 4;
                            default -> 0;
                        };
                        int bl = sec.sampleBlockLight(dx, ly, dz);
                        int aux = mat == 1 ? 1 : mat == 4 ? 15 : bl < 5 ? 0
                                : (bl >= 11 ? 8 : 1) + dominantLightFamily;
                        return OrionLodBrickBuilder.packVoxelMat(2047, e.rgb, mat, aux, mat == 4 ? 15 : 9);
                    }
                }
                break;
            }
            return 0;
        }

        // Surface-area proxy from the same shallow scan as the height map.
        // The high byte carries the chunk's authored light colour family.
        int nightFootprint(int x, int z, int span) {
            ensureSummary();
            int side = Math.min(16, span);
            int sum = 0;
            for (int dz = 0; dz < side; ++dz)
                for (int dx = 0; dx < side; ++dx)
                    sum += nightFlux256[((z + dz) << 4) | (x + dx)] & 255;
            if (sum == 0) return 0;
            int density = Math.max(1, Math.min(255, (sum * 16) / (side * side)));
            return density | (Math.floorMod(dominantLightFamily, 7) << 8);
        }

        void ensureSummary() {
            if (topY256 != null) {
                return;
            }
            final int[] tops = new int[256];
            final byte[] wats = new byte[256];
            final byte[] lights = new byte[256];
            final byte[] flux = new byte[256];
            java.util.Arrays.fill(tops, -32768);
            for (int lz = 0; lz < 16; lz++) {
                for (int lx = 0; lx < 16; lx++) {
                    final int cell = (lz << 4) | lx;
                    int topY = -32768;
                    int bestLight = 0;
                    int signal = 0;
                    boolean hitWater = false;
                    for (int sIdx = 0; sIdx < sectionsDesc.size(); sIdx++) {
                        final DecodedSection sec = sectionsDesc.get(sIdx);
                        if (sec.allAir || (dimKind == 1 && sec.baseY >= 120)) {
                            continue;
                        }
                        if (topY > -32000 && sec.baseY + 15 < topY - 24) {
                            break;
                        }
                        for (int ly = 15; ly >= 0; ly--) {
                            final int wy = sec.baseY + ly;
                            if (dimKind == 1 && wy >= 120) {
                                continue;
                            }
                            final int bl = sec.sampleBlockLight(lx, ly, lz);
                            if (bl > bestLight) {
                                bestLight = bl;
                            }
                            final PaletteEntry e = sec.sample(lx, ly, lz);
                            if (e == null || e.kind == KIND_AIR) {
                                continue;
                            }
                            if (topY <= -32000 || wy >= topY - 24) {
                                if (e.kind == KIND_EMISSIVE) signal += 16;
                                else if (e.kind == KIND_GLASS && bl >= 7) signal += bl >= 11 ? 5 : 2;
                                else if (e.kind == KIND_SOLID && bl >= 12 && topY <= -32000) signal += 1;
                            }
                            if (e.kind == KIND_EMISSIVE || e.kind == KIND_LAVA) {
                                bestLight = 15;
                            }
                            if (topY <= -32000) {
                                topY = wy;
                                hitWater = (e.kind == KIND_WATER);
                            } else if (wy < topY - 24) {
                                break;
                            }
                        }
                    }
                    tops[cell] = topY;
                    wats[cell] = (byte) (hitWater ? 1 : 0);
                    lights[cell] = (byte) Math.min(15, bestLight);
                    flux[cell] = (byte) Math.min(signal, 48);
                }
            }
            this.water256 = wats;
            this.maxLight256 = lights;
            this.nightFlux256 = flux;
            this.topY256 = tops;
        }
    }

    private static final class PaletteEntry {
        final int kind;
        final int rgb;

        PaletteEntry(int kind, int rgb) {
            this.kind = kind;
            this.rgb = rgb;
        }
    }

    private static final class DecodedSection {
        final int baseY;
        final PaletteEntry[] palette;
        final long[] data;
        final int bitsPerBlock;
        final int blocksPerLong;
        final long mask;
        final boolean allAir;
        final boolean bitSpanning;
        final int singleIdx; // 若 data == null，直接索引 palette[0]
        final byte[] blockLight;

        DecodedSection(
                int baseY,
                PaletteEntry[] palette,
                long[] data,
                int bitsPerBlock,
                int blocksPerLong,
                boolean allAir,
                boolean bitSpanning,
                byte[] blockLight
        ) {
            this.baseY = baseY;
            this.palette = palette;
            this.data = data;
            this.bitsPerBlock = bitsPerBlock;
            this.blocksPerLong = blocksPerLong;
            this.mask = (bitsPerBlock >= 64) ? -1L : ((1L << bitsPerBlock) - 1L);
            this.allAir = allAir;
            this.bitSpanning = bitSpanning;
            this.singleIdx = 0;
            this.blockLight = (blockLight != null && blockLight.length >= 2048) ? blockLight : null;
        }

        int sampleBlockLight(int lx, int ly, int lz) {
            if (blockLight == null) {
                return 0;
            }
            final int idx = (ly << 8) | (lz << 4) | lx;
            final int b = blockLight[idx >> 1] & 0xFF;
            return (idx & 1) == 0 ? (b & 0xF) : (b >>> 4);
        }

        PaletteEntry sample(int lx, int ly, int lz) {
            if (palette.length == 0) {
                return null;
            }
            if (palette.length == 1 || data == null || bitsPerBlock <= 0 || (!bitSpanning && blocksPerLong <= 0)) {
                return palette[singleIdx];
            }
            final int index = (ly << 8) | (lz << 4) | lx;
            final int palId;
            if (bitSpanning) {
                final int startBit = index * bitsPerBlock;
                final int longIdx = startBit >>> 6;
                if (longIdx < 0 || longIdx >= data.length) {
                    return palette[0];
                }
                final int bitOff = startBit & 63;
                long val = data[longIdx] >>> bitOff;
                if (bitOff + bitsPerBlock > 64 && longIdx + 1 < data.length) {
                    val |= data[longIdx + 1] << (64 - bitOff);
                }
                palId = (int) (val & mask);
            } else {
                final int longIdx = index / blocksPerLong;
                if (longIdx < 0 || longIdx >= data.length) {
                    return palette[0];
                }
                final int bitOff = (index % blocksPerLong) * bitsPerBlock;
                palId = (int) ((data[longIdx] >>> bitOff) & mask);
            }
            if (palId < 0 || palId >= palette.length) {
                return palette[0];
            }
            return palette[palId];
        }
    }

    /**
     * 只读读取磁盘已有区块 NBT（无磁盘区块返回 null）。只可在后台线程调用。
     */
    public static DecodedChunk readChunkDirect(OrionDirectMcaReader reader, int cx, int cz, int dimKind) {
        if (reader == null) {
            return null;
        }
        try {
            CompoundTag tag = reader.readChunkNbt(cx, cz);
            return tag != null ? decodeTag(tag, dimKind) : null;
        } catch (Throwable ignored) {
            return null;
        }
    }

    public static DecodedChunk readChunk(ChunkMap chunkMap, int cx, int cz, int dimKind) {
        if (chunkMap == null) {
            return null;
        }
        try {
            Optional<CompoundTag> opt = chunkMap.read(new ChunkPos(cx, cz)).join();
            if (opt == null || opt.isEmpty()) {
                return null;
            }
            return decodeTag(opt.get(), dimKind);
        } catch (Throwable ignored) {
            return null;
        }
    }

    public static DecodedChunk decodeTag(CompoundTag root, int dimKind) {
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

        List<DecodedSection> sections = new ArrayList<>(secList.size());
        int[] lightFamCounts = new int[7];
        for (int i = 0; i < secList.size(); i++) {
            CompoundTag sec = secList.getCompoundOrEmpty(i);
            int secY = sec.getByteOr("Y", (byte) 0);
            CompoundTag blockStates = sec.getCompoundOrEmpty("block_states");
            ListTag palList = !blockStates.isEmpty()
                    ? blockStates.getListOrEmpty("palette")
                    : sec.getListOrEmpty("Palette");
            if (palList.isEmpty()) {
                continue;
            }

            // 读取该段主群系（如有），用于修正草/水/树叶颜色
            String biomeName = "";
            CompoundTag biomesTag = sec.getCompoundOrEmpty("biomes");
            if (!biomesTag.isEmpty()) {
                ListTag biomePal = biomesTag.getListOrEmpty("palette");
                if (!biomePal.isEmpty()) {
                    biomeName = extractPaletteName(biomePal, 0, "");
                }
            }

            PaletteEntry[] pal = new PaletteEntry[palList.size()];
            boolean anyNonAir = false;
            for (int p = 0; p < palList.size(); p++) {
                String name = extractPaletteName(palList, p, "minecraft:air");
                boolean litFalse = isPaletteLitFalse(palList, p);
                PaletteEntry entry = classifyBlock(name, biomeName, litFalse);
                pal[p] = entry;
                if (entry.kind != KIND_AIR) {
                    anyNonAir = true;
                }
                int lf = OrionLodBlockAtlas.lightColorFamilyForBlock(name, litFalse);
                if (lf >= 0 && lf < 7) {
                    lightFamCounts[lf]++;
                }
            }
            if (!anyNonAir) {
                continue;
            }

            long[] data = null;
            int bits = 0;
            int perLong = 0;
            boolean spanning = false;
            if (pal.length > 1) {
                Optional<long[]> dataOpt = !blockStates.isEmpty()
                        ? blockStates.getLongArray("data")
                        : sec.getLongArray("BlockStates");
                if (dataOpt.isPresent()) {
                    data = dataOpt.get();
                    bits = Math.max(4, 32 - Integer.numberOfLeadingZeros(pal.length - 1));
                    perLong = 64 / bits;
                    int expectedNonSpanningLongs = (4096 + perLong - 1) / perLong;
                    spanning = (dataVersion > 0 && dataVersion < 2529) || data.length < expectedNonSpanningLongs;
                }
            }
            byte[] blockLight = sec.getByteArray("BlockLight").orElse(null);

            sections.add(new DecodedSection(secY << 4, pal, data, bits, perLong, false, spanning, blockLight));
        }

        if (sections.isEmpty()) {
            return null;
        }
        sections.sort(Comparator.comparingInt((DecodedSection s) -> s.baseY).reversed());
        int domFam = 0;
        int bestCount = 0;
        for (int f = 0; f < 7; f++) {
            if (lightFamCounts[f] > bestCount) {
                bestCount = lightFamCounts[f];
                domFam = f;
            }
        }
        return new DecodedChunk(sections, dimKind, domFam);
    }

    static String extractPaletteName(ListTag palList, int index, String fallback) {
        if (palList == null || index < 0 || index >= palList.size()) {
            return fallback;
        }
        Optional<String> direct = palList.getString(index);
        if (direct.isPresent() && !direct.get().isEmpty()) {
            return direct.get();
        }
        Optional<CompoundTag> compOpt = palList.getCompound(index);
        if (compOpt.isPresent()) {
            CompoundTag c = compOpt.get();
            String s = c.getStringOr("id", "");
            if (!s.isEmpty()) {
                return s;
            }
            s = c.getStringOr("Name", "");
            if (!s.isEmpty()) {
                return s;
            }
            s = c.getStringOr("", "");
            if (!s.isEmpty()) {
                return s;
            }
            s = c.getStringOr("name", "");
            if (!s.isEmpty()) {
                return s;
            }
        }
        return fallback;
    }

    static boolean isPaletteLitFalse(ListTag palList, int index) {
        if (palList == null || index < 0 || index >= palList.size()) {
            return false;
        }
        Optional<CompoundTag> compOpt = palList.getCompound(index);
        if (compOpt.isEmpty()) {
            return false;
        }
        CompoundTag c = compOpt.get();
        CompoundTag props = c.getCompoundOrEmpty("properties");
        if (props.isEmpty()) {
            props = c.getCompoundOrEmpty("Properties");
        }
        return !props.isEmpty() && "false".equals(props.getStringOr("lit", ""));
    }

    public static void sampleFootprint(
            DecodedChunk chunk,
            int lx0, int lz0, int span, int seaLevel,
            ByteBuffer outBuf, int cellIndex
    ) {
        if (chunk == null || chunk.sectionsDesc.isEmpty()) {
            sampleColumn(chunk, lx0, lz0, outBuf, cellIndex);
            return;
        }
        chunk.ensureSummary();
        final int xEnd = Math.min(16, lx0 + Math.max(1, span));
        final int zEnd = Math.min(16, lz0 + Math.max(1, span));
        int bestDryX = lx0, bestDryZ = lz0, bestDryY = -32768;
        int bestWatX = lx0, bestWatZ = lz0, bestWatY = -32768;
        int waterCount = 0;
        int maxLight = 0;
        for (int lz = lz0; lz < zEnd; lz++) {
            for (int lx = lx0; lx < xEnd; lx++) {
                final int cell = (lz << 4) | lx;
                final int ty = chunk.topY256[cell];
                final int bl = chunk.maxLight256[cell] & 0xFF;
                if (bl > maxLight) {
                    maxLight = bl;
                }
                if (ty <= -32000) {
                    continue;
                }
                if (chunk.water256[cell] != 0) {
                    waterCount++;
                    if (ty > bestWatY) {
                        bestWatY = ty;
                        bestWatX = lx;
                        bestWatZ = lz;
                    }
                } else if (ty > bestDryY) {
                    bestDryY = ty;
                    bestDryX = lx;
                    bestDryZ = lz;
                }
            }
        }
        final int pickX, pickZ;
        if (waterCount == 0 || bestDryY >= bestWatY + (span >= 8 ? 3 : 1)) {
            pickX = bestDryX;
            pickZ = bestDryZ;
        } else {
            pickX = bestWatX;
            pickZ = bestWatZ;
        }
        sampleColumn(chunk, pickX, pickZ, outBuf, cellIndex);
        final int flags = outBuf.get(cellIndex * 16 + 7) & 0xFF;
        final boolean isWat = (flags & 0x08) != 0 || (flags & 0x07) == OrionLodColorPalette.MAT_WATER;
        if (!isWat) {
            outBuf.put(cellIndex * 16 + 12, (byte) Math.min(15, maxLight));
        }
    }

    /**
     * 从已解码区块抽取指定列 (lx, lz ∈ [0..15]) 写入 16-byte OrionLodColumn 槽位。
     */
    public static void sampleColumn(
            DecodedChunk chunk,
            int lx, int lz,
            ByteBuffer outBuf, int cellIndex
    ) {
        if (chunk == null || chunk.sectionsDesc.isEmpty()) {
            OrionLodColorPalette.writeColumn(
                    outBuf, cellIndex,
                    -32768, -32768, 0, 0, 0,
                    0, false, false, 0, 0, 0, 0, 0
            );
            return;
        }

        PaletteEntry topEntry = null;
        int topBlockY = -32768;
        boolean foundWater = false;
        int waterTopY = -32768;
        PaletteEntry waterEntry = null;
        PaletteEntry solidBelow = null;
        int solidBelowY = -32768;

        int scannedNonAir = 0;
        final List<DecodedSection> secs = chunk.sectionsDesc;
        for (int sIdx = 0; sIdx < secs.size(); sIdx++) {
            final DecodedSection sec = secs.get(sIdx);
            if (sec.allAir) {
                continue;
            }
            // 下界跳过顶部基岩层 (Y >= 120)，免得看到基岩盖子
            if (chunk.dimKind == 1 && sec.baseY >= 120) {
                continue;
            }

            for (int ly = 15; ly >= 0; ly--) {
                final int worldY = sec.baseY + ly;
                if (chunk.dimKind == 1 && worldY >= 120) {
                    continue;
                }
                final PaletteEntry e = sec.sample(lx, ly, lz);
                if (e == null || e.kind == KIND_AIR) {
                    continue;
                }
                scannedNonAir++;

                if (e.kind == KIND_WATER) {
                    // Water below an overhang is the lower layer, not the roof.
                    if (topEntry != null && !foundWater) break;
                    if (!foundWater) {
                        foundWater = true;
                        waterTopY = worldY;
                        waterEntry = e;
                    }
                    if (topEntry == null) {
                        topEntry = e;
                        topBlockY = worldY;
                    }
                    if (scannedNonAir > 28) {
                        break;
                    }
                    continue;
                }

                if (topEntry == null) {
                    topEntry = e;
                    topBlockY = worldY;
                    if (foundWater) {
                        break;
                    }
                    continue;
                }
                if (worldY < topBlockY - 3) {
                    break;
                }
                if (e.kind != KIND_LEAVES) {
                    solidBelow = e;
                    solidBelowY = worldY;
                    if (worldY <= topBlockY - 2) {
                        break;
                    }
                }
                if (scannedNonAir > 28) {
                    break;
                }
            }
            if ((foundWater && solidBelow != null) || (topEntry != null && solidBelow != null && solidBelowY <= topBlockY - 2) || scannedNonAir > 28) {
                break;
            }
        }

        if (topEntry == null) {
            OrionLodColorPalette.writeColumn(
                    outBuf, cellIndex,
                    -32768, -32768, 0, 0, 0,
                    0, false, false, 0, 0, 0, 0, 0
            );
            return;
        }

        final PaletteEntry surface = foundWater ? waterEntry : topEntry;
        final int effTopBlockY = foundWater ? waterTopY : topBlockY;
        final int topFaceY = effTopBlockY + 1;
        final int subFaceY = (solidBelowY > -32000 ? solidBelowY : (effTopBlockY - 4)) + 1;
        final int subRgb = (solidBelow != null) ? solidBelow.rgb : surface.rgb;

        int matId = OrionLodColorPalette.MAT_OPAQUE;
        if (surface.kind == KIND_WATER) matId = OrionLodColorPalette.MAT_WATER;
        else if (surface.kind == KIND_LEAVES) matId = OrionLodColorPalette.MAT_FOLIAGE;
        else if (surface.kind == KIND_SNOW_ICE) matId = OrionLodColorPalette.MAT_ICE_SNOW;
        else if (surface.kind == KIND_EMISSIVE) matId = OrionLodColorPalette.MAT_EMISSIVE;

        int waterDepthByte = 0;
        if (foundWater) {
            int wd = Math.max(1, waterTopY - (solidBelowY > -32000 ? solidBelowY : (waterTopY - 8)));
            waterDepthByte = Math.min(255, wd * 8);
        }

        OrionLodColorPalette.writeColumn(
                outBuf, cellIndex,
                topFaceY, subFaceY,
                (surface.rgb >> 16) & 0xFF, (surface.rgb >> 8) & 0xFF, surface.rgb & 0xFF,
                matId, foundWater, true,
                (subRgb >> 16) & 0xFF, (subRgb >> 8) & 0xFF, subRgb & 0xFF,
                chunk.dimKind == 1 ? 185 : 245, waterDepthByte
        );
    }

    static int fallbackRgbForBlock(String fullName) {
        return classifyBlock(fullName, "").rgb;
    }

    private static PaletteEntry classifyBlock(String fullName, String biomeName) {
        return classifyBlock(fullName, biomeName, false);
    }

    private static PaletteEntry classifyBlock(String fullName, String biomeName, boolean litFalse) {
        if (fullName == null) {
            return new PaletteEntry(KIND_AIR, 0);
        }
        String name = fullName;
        int colon = fullName.indexOf(':');
        if (colon >= 0) {
            name = fullName.substring(colon + 1);
        }

        if ("air".equals(name) || "cave_air".equals(name) || "void_air".equals(name)
                || "barrier".equals(name) || "structure_void".equals(name)) {
            return new PaletteEntry(KIND_AIR, 0);
        }

        if ("glass".equals(name) || "glass_pane".equals(name) || "tinted_glass".equals(name)
                || name.endsWith("_stained_glass") || name.endsWith("_stained_glass_pane")) {
            return new PaletteEntry(KIND_GLASS, 0x9EB4C4);
        }

        if ("water".equals(name) || "bubble_column".equals(name) || "kelp".equals(name)
                || "kelp_plant".equals(name) || "seagrass".equals(name) || "tall_seagrass".equals(name)) {
            int wc = 0x3D74DC;
            if (biomeName.contains("cold") || biomeName.contains("frozen")) wc = 0x395AC2;
            else if (biomeName.contains("warm") || biomeName.contains("lukewarm")) wc = 0x43A8D5;
            else if (biomeName.contains("swamp")) wc = 0x617B64;
            return new PaletteEntry(KIND_WATER, wc);
        }

        if ("lava".equals(name) || "magma_block".equals(name) || "glowstone".equals(name)
                || "sea_lantern".equals(name) || "shroomlight".equals(name) || name.endsWith("_froglight")
                || "lantern".equals(name) || "soul_lantern".equals(name) || "jack_o_lantern".equals(name)
                || "beacon".equals(name) || "end_rod".equals(name)
                || "nether_portal".equals(name) || "conduit".equals(name)
                || "crying_obsidian".equals(name) || "respawn_anchor".equals(name)
                || (!litFalse && ("redstone_lamp".equals(name) || "copper_bulb".equals(name)
                        || "campfire".equals(name) || "soul_campfire".equals(name)))) {
            int col = switch (name) {
                case "sea_lantern" -> 0xE8F6F2;
                case "end_rod" -> 0xE4ECFF;
                case "beacon" -> 0xE6F4FF;
                case "soul_lantern", "soul_campfire", "soul_torch", "soul_fire" -> 0x3DC4FF;
                case "conduit" -> 0x4DDCFF;
                case "redstone_lamp" -> 0xFF5A22;
                case "redstone_torch" -> 0xFF2E12;
                case "lava" -> 0xFF7B24;
                case "magma_block" -> 0xD6531A;
                case "glowstone" -> 0xFFC98B;
                case "shroomlight" -> 0xFFB25C;
                case "ochre_froglight" -> 0xFFE8AE;
                case "verdant_froglight" -> 0x8BE89C;
                case "pearlescent_froglight" -> 0xE5B6F2;
                case "crying_obsidian", "respawn_anchor", "nether_portal" -> 0xB058FF;
                default -> 0xFFA645;
            };
            return new PaletteEntry(KIND_EMISSIVE, col);
        }

        if (name.endsWith("_leaves") || "vine".equals(name) || "azalea".equals(name) || "moss_carpet".equals(name)) {
            int fc = 0x579D31;
            if (name.contains("spruce")) fc = 0x436943;
            else if (name.contains("birch")) fc = 0x739E52;
            else if (name.contains("cherry")) fc = 0xF0A8C8;
            else if (biomeName.contains("swamp") || biomeName.contains("mangrove")) fc = 0x6A7039;
            else if (biomeName.contains("savanna") || biomeName.contains("badlands")) fc = 0xAEA42A;
            return new PaletteEntry(KIND_LEAVES, fc);
        }

        if ("snow".equals(name) || "snow_block".equals(name) || "powder_snow".equals(name)
                || "ice".equals(name) || "packed_ice".equals(name) || "blue_ice".equals(name) || "frosted_ice".equals(name)) {
            return new PaletteEntry(KIND_SNOW_ICE, name.contains("ice") ? 0x97C3F5 : 0xEDF4FA);
        }

        if ("grass_block".equals(name) || "short_grass".equals(name) || "tall_grass".equals(name)
                || "fern".equals(name) || "large_fern".equals(name) || "moss_block".equals(name)) {
            int gc = 0x72B44E;
            if (biomeName.contains("snow") || biomeName.contains("frozen") || biomeName.contains("grove")) gc = 0x80B497;
            else if (biomeName.contains("taiga") || biomeName.contains("windswept")) gc = 0x86B783;
            else if (biomeName.contains("savanna") || biomeName.contains("desert")) gc = 0xBFB755;
            else if (biomeName.contains("jungle")) gc = 0x59C93C;
            else if (biomeName.contains("swamp")) gc = 0x6A7039;
            return new PaletteEntry(KIND_SOLID, gc);
        }

        if ("sand".equals(name) || "sandstone".equals(name) || "smooth_sandstone".equals(name)) return new PaletteEntry(KIND_SOLID, 0xDBD3A0);
        if ("red_sand".equals(name) || "red_sandstone".equals(name)) return new PaletteEntry(KIND_SOLID, 0xBF6721);
        if ("dirt".equals(name) || "coarse_dirt".equals(name) || "farmland".equals(name) || "dirt_path".equals(name)) return new PaletteEntry(KIND_SOLID, 0x866043);
        if ("podzol".equals(name)) return new PaletteEntry(KIND_SOLID, 0x6E5130);
        if ("mycelium".equals(name)) return new PaletteEntry(KIND_SOLID, 0x6F626E);
        if ("mud".equals(name) || "packed_mud".equals(name) || "mud_bricks".equals(name)) return new PaletteEntry(KIND_SOLID, 0x5B4A42);
        if ("gravel".equals(name) || "clay".equals(name)) return new PaletteEntry(KIND_SOLID, 0x888B90);
        if ("stone".equals(name) || "cobblestone".equals(name) || "andesite".equals(name) || "stone_bricks".equals(name)) return new PaletteEntry(KIND_SOLID, 0x7E8082);
        if ("granite".equals(name) || "bricks".equals(name) || "dripstone_block".equals(name)) return new PaletteEntry(KIND_SOLID, 0x956755);
        if ("diorite".equals(name) || "calcite".equals(name)) return new PaletteEntry(KIND_SOLID, 0xD2D2D4);
        if ("deepslate".equals(name) || "cobbled_deepslate".equals(name) || "deepslate_bricks".equals(name) || "deepslate_tiles".equals(name) || "tuff".equals(name)) return new PaletteEntry(KIND_SOLID, 0x525259);
        if ("sculk".equals(name)) return new PaletteEntry(KIND_SOLID, 0x0E232A);
        if (name.contains("prismarine")) return new PaletteEntry(KIND_SOLID, name.contains("dark") ? 0x335B4C : 0x63A293);
        if (name.contains("copper")) {
            if (name.contains("oxidized")) return new PaletteEntry(KIND_SOLID, 0x52A284);
            if (name.contains("weathered")) return new PaletteEntry(KIND_SOLID, 0x6C9A6E);
            if (name.contains("exposed")) return new PaletteEntry(KIND_SOLID, 0xA17D67);
            return new PaletteEntry(KIND_SOLID, 0xC06B4E);
        }
        if (name.contains("terracotta")) {
            if (name.startsWith("white_")) return new PaletteEntry(KIND_SOLID, 0xD2B2A1);
            if (name.startsWith("orange_")) return new PaletteEntry(KIND_SOLID, 0xA15325);
            if (name.startsWith("yellow_")) return new PaletteEntry(KIND_SOLID, 0xBA8523);
            if (name.startsWith("red_")) return new PaletteEntry(KIND_SOLID, 0x8F3D2E);
            if (name.startsWith("brown_")) return new PaletteEntry(KIND_SOLID, 0x4D3323);
            if (name.startsWith("light_gray_") || name.startsWith("gray_")) return new PaletteEntry(KIND_SOLID, 0x6D5A52);
            return new PaletteEntry(KIND_SOLID, 0x9E6045);
        }
        if (name.contains("concrete") || name.contains("wool")) {
            if (name.startsWith("white_")) return new PaletteEntry(KIND_SOLID, 0xE2E4E6);
            if (name.startsWith("light_gray_")) return new PaletteEntry(KIND_SOLID, 0x9B9B96);
            if (name.startsWith("gray_")) return new PaletteEntry(KIND_SOLID, 0x4D5054);
            if (name.startsWith("black_")) return new PaletteEntry(KIND_SOLID, 0x1D1E22);
            if (name.startsWith("red_")) return new PaletteEntry(KIND_SOLID, 0x9A2E2A);
            if (name.startsWith("orange_")) return new PaletteEntry(KIND_SOLID, 0xDF6A1D);
            if (name.startsWith("yellow_")) return new PaletteEntry(KIND_SOLID, 0xE7B827);
            if (name.startsWith("lime_")) return new PaletteEntry(KIND_SOLID, 0x6CB427);
            if (name.startsWith("green_")) return new PaletteEntry(KIND_SOLID, 0x4B6B28);
            if (name.startsWith("cyan_")) return new PaletteEntry(KIND_SOLID, 0x1F808D);
            if (name.startsWith("light_blue_")) return new PaletteEntry(KIND_SOLID, 0x3BA6D6);
            if (name.startsWith("blue_")) return new PaletteEntry(KIND_SOLID, 0x2F3F9C);
            if (name.startsWith("purple_")) return new PaletteEntry(KIND_SOLID, 0x702BA2);
            if (name.startsWith("magenta_")) return new PaletteEntry(KIND_SOLID, 0xB83E9E);
            if (name.startsWith("pink_")) return new PaletteEntry(KIND_SOLID, 0xDF8AA6);
            if (name.startsWith("brown_")) return new PaletteEntry(KIND_SOLID, 0x694228);
        }
        if ("quartz_block".equals(name) || "smooth_quartz".equals(name)) return new PaletteEntry(KIND_SOLID, 0xEBE6DF);
        if ("iron_block".equals(name)) return new PaletteEntry(KIND_SOLID, 0xDCDCDC);
        if ("gold_block".equals(name)) return new PaletteEntry(KIND_SOLID, 0xF5D248);
        if ("diamond_block".equals(name)) return new PaletteEntry(KIND_SOLID, 0x62EDE4);
        if ("netherrack".equals(name) || "crimson_nylium".equals(name) || "nether_bricks".equals(name) || "red_nether_bricks".equals(name)) return new PaletteEntry(KIND_SOLID, 0x783232);
        if ("warped_nylium".equals(name)) return new PaletteEntry(KIND_SOLID, 0x267A6F);
        if ("soul_sand".equals(name) || "soul_soil".equals(name)) return new PaletteEntry(KIND_SOLID, 0x524135);
        if ("basalt".equals(name) || "blackstone".equals(name) || "obsidian".equals(name) || "crying_obsidian".equals(name)) return new PaletteEntry(KIND_SOLID, 0x3C3B45);
        if ("end_stone".equals(name) || "end_stone_bricks".equals(name)) return new PaletteEntry(KIND_SOLID, 0xDBDF9E);
        if (name.contains("purpur")) return new PaletteEntry(KIND_SOLID, 0xA87AA8);
        if (name.endsWith("_log") || name.endsWith("_wood") || name.endsWith("_planks") || name.endsWith("_hyphae")) {
            if (name.startsWith("spruce_")) return new PaletteEntry(KIND_SOLID, 0x5C4028);
            if (name.startsWith("birch_")) return new PaletteEntry(KIND_SOLID, 0xC8B87A);
            if (name.startsWith("dark_oak_")) return new PaletteEntry(KIND_SOLID, 0x422B18);
            if (name.startsWith("acacia_")) return new PaletteEntry(KIND_SOLID, 0xA85A32);
            if (name.startsWith("jungle_")) return new PaletteEntry(KIND_SOLID, 0x9C6E4B);
            if (name.startsWith("mangrove_")) return new PaletteEntry(KIND_SOLID, 0x733630);
            if (name.startsWith("cherry_")) return new PaletteEntry(KIND_SOLID, 0xDCA3AE);
            if (name.startsWith("bamboo_")) return new PaletteEntry(KIND_SOLID, 0xC6B24E);
            if (name.startsWith("crimson_")) return new PaletteEntry(KIND_SOLID, 0x6B2F43);
            if (name.startsWith("warped_")) return new PaletteEntry(KIND_SOLID, 0x2D7670);
            return new PaletteEntry(KIND_SOLID, 0x7A5C3C);
        }

        return new PaletteEntry(KIND_SOLID, 0x828480);
    }
}
