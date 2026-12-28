// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.lod;

import java.util.Arrays;

/**
 * Far-Field Voxel RT (Phase 1.5 + Phase 2) — 8×8×8 空心化表层 Brick 构建器。
 * <p>
 * 32-bit {@code FarLodVoxelMat} 布局（零额外显存，同时支持近中景 16×16 真纹理与远景 Mip4 均色）：
 * <ul>
 *   <li>bits  0..10 (11 bit): {@code tileId}（0..2046，2047 = NO_TILE）</li>
 *   <li>bits 11..22 (12 bit): {@code RGB444}（有 tileId 时为群系/方块 tint，无 tileId 时为完整基色）</li>
 *   <li>bits 23..25 ( 3 bit): {@code matClass}（0=Solid, 1=Water, 2=Foliage, 3=Glass/Snow, 4=Emissive）</li>
 *   <li>bits 26..29 ( 4 bit): {@code aux4}（水深档 / 自发光 15 / 夜景建筑光源族）</li>
 *   <li>bits 30..31 ( 2 bit): {@code skyAo2}（0→6/15, 1→9/15, 2→12/15, 3→15/15）</li>
 * </ul>
 * 16m 区块内边界体素（{@code (x & 15) == 0 || 15} / {@code (z & 15) == 0 || 15}）全部保守保留，
 * 杜绝 L0 原版视距裁剪切开 32m 列时暴露地下空心天空缝。
 */
public final class OrionLodBrickBuilder {

    public static final int NO_TILE_SENTINEL = 2047;

    public record ColumnBricks(
            byte[] metaBytes,
            byte[] maskBytes,
            int[] voxelMats,
            int brickCount
    ) {
        public static final ColumnBricks EMPTY = new ColumnBricks(new byte[0], new byte[0], new int[0], 0);

        public boolean isEmpty() {
            return brickCount <= 0 || metaBytes.length == 0 || maskBytes.length == 0 || voxelMats.length == 0;
        }
    }

    private static final int[] HORIZON_DX = {1, -1, 0, 0, 1, 1, -1, -1};
    private static final int[] HORIZON_DZ = {0, 0, 1, -1, 1, -1, 1, -1};
    private static final float[] HORIZON_DIAG = {1.0f, 1.0f, 1.0f, 1.0f, 1.4142135f, 1.4142135f, 1.4142135f, 1.4142135f};
    private static final int[] HORIZON_RADII = {1, 3, 6};

    private OrionLodBrickBuilder() {
    }

    public static int packVoxelMat(int tileId, int rgb24, int matClass, int aux4, int skyAo4) {
        final int safeTile = (tileId >= 0 && tileId < NO_TILE_SENTINEL) ? tileId : NO_TILE_SENTINEL;
        final int r4 = Math.min(15, (((rgb24 >> 16) & 0xFF) * 15 + 127) / 255);
        final int g4 = Math.min(15, (((rgb24 >> 8) & 0xFF) * 15 + 127) / 255);
        final int b4 = Math.min(15, ((rgb24 & 0xFF) * 15 + 127) / 255);
        final int rgb444 = (r4 << 8) | (g4 << 4) | b4;
        final int skyAo2 = (skyAo4 >= 14) ? 3 : ((skyAo4 >= 11) ? 2 : ((skyAo4 >= 8) ? 1 : 0));
        return (safeTile & 0x7FF)
                | ((rgb444 & 0xFFF) << 11)
                | ((matClass & 7) << 23)
                | ((aux4 & 15) << 26)
                | ((skyAo2 & 3) << 30);
    }

    private static int multiplyRgb(int texRgb, int tintRgb) {
        if (tintRgb == 0xFFFFFF) {
            return texRgb & 0xFFFFFF;
        }
        if (texRgb == 0xFFFFFF) {
            return tintRgb & 0xFFFFFF;
        }
        final int r = (((texRgb >> 16) & 0xFF) * ((tintRgb >> 16) & 0xFF) + 127) / 255;
        final int g = (((texRgb >> 8) & 0xFF) * ((tintRgb >> 8) & 0xFF) + 127) / 255;
        final int b = ((texRgb & 0xFF) * (tintRgb & 0xFF) + 127) / 255;
        return (r << 16) | (g << 8) | b;
    }

    private static int resolveTintForTile(
            OrionLodBlockAtlas.BlockVisual cur,
            int tileId,
            int grassRgb,
            int foliageRgb,
            int waterRgb
    ) {
        final int tint = switch (cur.tintMode()) {
            case OrionLodBlockAtlas.TINT_GRASS -> grassRgb;
            case OrionLodBlockAtlas.TINT_FOLIAGE -> foliageRgb;
            case OrionLodBlockAtlas.TINT_WATER -> waterRgb;
            case OrionLodBlockAtlas.TINT_SPRUCE -> 0x5B865B;
            case OrionLodBlockAtlas.TINT_BIRCH -> 0x80AD5E;
            case OrionLodBlockAtlas.TINT_CHERRY -> 0xFFFFFF;
            default -> 0xFFFFFF;
        };
        if (tileId >= 0 && tileId < NO_TILE_SENTINEL) {
            return tint;
        }
        // tileId 超出 11-bit 或无图块时回退为烘焙均色
        if (tileId >= 0 && tileId < OrionLodBlockAtlas.MAX_TILES) {
            final int avg = OrionLodBlockAtlas.getTileAvgRgb(tileId);
            if (avg >= 0) {
                return multiplyRgb(avg, tint);
            }
        }
        if (cur.tintMode() == OrionLodBlockAtlas.TINT_GRASS) return grassRgb;
        if (cur.tintMode() == OrionLodBlockAtlas.TINT_FOLIAGE) return foliageRgb;
        if (cur.tintMode() == OrionLodBlockAtlas.TINT_WATER) return waterRgb;
        return cur.fallbackRgb();
    }

    private static int mapMatClass(OrionLodBlockAtlas.BlockVisual vis) {
        final int mb = vis.materialByte();
        if (mb == OrionLodBlockAtlas.MAT_WATER) return 1;
        if (mb == OrionLodBlockAtlas.MAT_LEAVES) return 2;
        if (mb == OrionLodBlockAtlas.MAT_LAVA || mb == OrionLodBlockAtlas.MAT_EMISSIVE) return 4;
        if (vis.transparentPass()) return 3;
        return 0;
    }

    private static boolean isOpaqueSolidOccluder(OrionLodBlockAtlas.BlockVisual vis) {
        final int mb = vis.materialByte();
        return mb != OrionLodBlockAtlas.MAT_AIR
                && mb != OrionLodBlockAtlas.MAT_WATER
                && mb != OrionLodBlockAtlas.MAT_LEAVES
                && vis.occluder()
                && !vis.transparentPass();
    }

    private static boolean isSolidOrWater(OrionLodBlockAtlas.BlockVisual vis) {
        final int mb = vis.materialByte();
        return mb == OrionLodBlockAtlas.MAT_WATER || isOpaqueSolidOccluder(vis);
    }

    private static int computeVoxelSkyAo4(int[] skyHorizonY, int lx, int lz, int worldY, int xzStep) {
        if (skyHorizonY == null) {
            return 15;
        }
        float occSum = 0.0f;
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
            occSum += (maxSlope > 0.0f) ? (maxSlope / (maxSlope + 0.85f)) : 0.0f;
        }
        final float occ = occSum * 0.125f;
        if (occ < 0.12f) return 15;
        if (occ < 0.28f) return 12;
        if (occ < 0.48f) return 9;
        return 6;
    }

    /**
     * 每工作线程复用的 Brick 收集器，避免高频堆分配。
     */
    public static final class Collector {
        private byte[] metaBuf = new byte[128 * 16];
        private int metaPos = 0;
        private byte[] maskBuf = new byte[128 * 64];
        private int maskPos = 0;
        private int[] matBuf = new int[4096];
        private int matPos = 0;
        private int brickCount = 0;

        private final long[] subMasks = new long[8];
        private final int[] brickMats = new int[512];

        public void reset() {
            metaPos = 0;
            maskPos = 0;
            matPos = 0;
            brickCount = 0;
        }

        public ColumnBricks finish() {
            if (brickCount <= 0 || matPos <= 0) {
                return ColumnBricks.EMPTY;
            }
            return new ColumnBricks(
                    Arrays.copyOf(metaBuf, metaPos),
                    Arrays.copyOf(maskBuf, maskPos),
                    Arrays.copyOf(matBuf, matPos),
                    brickCount
            );
        }

        private void ensureMetaCapacity(int extra) {
            if (metaPos + extra > metaBuf.length) {
                metaBuf = Arrays.copyOf(metaBuf, Math.max(metaBuf.length * 2, metaPos + extra));
            }
        }

        private void ensureMaskCapacity(int extra) {
            if (maskPos + extra > maskBuf.length) {
                maskBuf = Arrays.copyOf(maskBuf, Math.max(maskBuf.length * 2, maskPos + extra));
            }
        }

        private void ensureMatCapacity(int extra) {
            if (matPos + extra > matBuf.length) {
                matBuf = Arrays.copyOf(matBuf, Math.max(matBuf.length * 2, matPos + extra));
            }
        }

        private void emitBrick(
                int localBrickX, int localBrickY, int localBrickZ,
                int minX, int minY, int minZ,
                int maxX, int maxY, int maxZ,
                int flags
        ) {
            final int voxelBaseOffset = matPos;
            int subMaskByte = 0;
            int added = 0;

            for (int s = 0; s < 8; s++) {
                long m = subMasks[s];
                if (m == 0L) {
                    continue;
                }
                subMaskByte |= (1 << s);
                final int cnt = Long.bitCount(m);
                ensureMatCapacity(cnt);
                final int baseSlot = s << 6;
                while (m != 0L) {
                    final int bit = Long.numberOfTrailingZeros(m);
                    m &= (m - 1L);
                    matBuf[matPos++] = brickMats[baseSlot | bit];
                    added++;
                }
            }
            if (added == 0) {
                return;
            }

            final int packedBounds = (minX & 7)
                    | ((minY & 7) << 3)
                    | ((minZ & 7) << 6)
                    | (((maxX - 1) & 7) << 9)
                    | (((maxY - 1) & 7) << 12)
                    | (((maxZ - 1) & 7) << 15);

            ensureMetaCapacity(16);
            writeShortLE(metaBuf, metaPos, localBrickX);
            writeShortLE(metaBuf, metaPos + 2, localBrickY);
            writeShortLE(metaBuf, metaPos + 4, localBrickZ);
            metaBuf[metaPos + 6] = (byte) (subMaskByte & 0xFF);
            metaBuf[metaPos + 7] = (byte) (flags & 0xFF);
            writeIntLE(metaBuf, metaPos + 8, voxelBaseOffset);
            writeIntLE(metaBuf, metaPos + 12, packedBounds);
            metaPos += 16;

            ensureMaskCapacity(64);
            for (int s = 0; s < 8; s++) {
                writeLongLE(maskBuf, maskPos + s * 8, subMasks[s]);
            }
            maskPos += 64;
            brickCount++;
        }

        /**
         * 从 OrionVoxelLodMesher 已构建好的 32×32×32 切片直接提取 6 邻域空心化 8×8×8 表层 Brick。
         */
        public void collect3DSlice(
                int sliceBaseY,
                int xzStep,
                int yStep,
                int seaLevel,
                OrionLodBlockAtlas.BlockVisual[] grid,
                byte[] gridLight,
                byte[] gridLightColor,
                int[] skyHorizonY,
                OrionVoxelLodMesher.Chunk3DData[] chunks,
                int chunksPerSide,
                int grassRgb,
                int foliageRgb,
                int waterRgb,
                int[] fallbackGrassRgb32,
                int[] fallbackFoliageRgb32,
                int[] fallbackWaterRgb32
        ) {
            final int dim = 32;
            final int baseBrickY = Math.floorDiv(sliceBaseY, 8);
            final boolean protectInnerChunkBorder = (xzStep == 1);

            for (int by = 0; by < 4; by++) {
                final int y0 = by * 8;
                final int brickY = baseBrickY + by;
                for (int bz = 0; bz < 4; bz++) {
                    final int z0 = bz * 8;
                    for (int bx = 0; bx < 4; bx++) {
                        final int x0 = bx * 8;

                        Arrays.fill(subMasks, 0L);
                        int minX = 8, minY = 8, minZ = 8;
                        int maxX = 0, maxY = 0, maxZ = 0;
                        int flags = 0;
                        int kept = 0;

                        for (int ly = 0; ly < 8; ly++) {
                            final int y = y0 + ly;
                            final int worldY = sliceBaseY + y * yStep;
                            final int yRow = y * dim;
                            for (int lz = 0; lz < 8; lz++) {
                                final int z = z0 + lz;
                                final int yzRow = (yRow + z) * dim;
                                final int cellZRel = (z * xzStep) >> 4;
                                for (int lx = 0; lx < 8; lx++) {
                                    final int x = x0 + lx;
                                    final int gIdx = yzRow + x;
                                    final OrionLodBlockAtlas.BlockVisual cur = grid[gIdx];
                                    final int mb = cur.materialByte();
                                    if (mb == OrionLodBlockAtlas.MAT_AIR) {
                                        continue;
                                    }

                                    final boolean onXOuter = (x == 0 || x == 31);
                                    final boolean onZOuter = (z == 0 || z == 31);
                                    final boolean onInnerChunkSeam = protectInnerChunkBorder
                                            && (x == 15 || x == 16 || z == 15 || z == 16);
                                    final int cellIdx2d = (z << 5) | x;
                                    // 仅保护地表以下 8 格内的内部区块立面，避免 60 格深地下纯岩石墙膨胀体素池
                                    final boolean keepInnerBorder = onInnerChunkSeam
                                            && (skyHorizonY == null || worldY >= skyHorizonY[cellIdx2d] - 8);
                                    final boolean onXBorder = onXOuter || keepInnerBorder;
                                    final boolean onZBorder = onZOuter || keepInnerBorder;

                                    // 6 邻域表层空心剔除：L0 严格保护地表附近 16m 区块边界立面，防近场裁剪切开时露缝
                                    if (mb == OrionLodBlockAtlas.MAT_WATER) {
                                        final boolean topAir = (y == 31)
                                                || grid[((y + 1) * dim + z) * dim + x].materialByte() == OrionLodBlockAtlas.MAT_AIR;
                                        if (!topAir) {
                                            final boolean sideAir = onXBorder || onZBorder
                                                    || (x > 0 && grid[gIdx - 1].materialByte() == OrionLodBlockAtlas.MAT_AIR)
                                                    || (x < 31 && grid[gIdx + 1].materialByte() == OrionLodBlockAtlas.MAT_AIR)
                                                    || (z > 0 && grid[gIdx - dim].materialByte() == OrionLodBlockAtlas.MAT_AIR)
                                                    || (z < 31 && grid[gIdx + dim].materialByte() == OrionLodBlockAtlas.MAT_AIR);
                                            if (!sideAir) {
                                                continue;
                                            }
                                        }
                                    } else {
                                        if (!onXBorder && !onZBorder && y > 0 && y < 31) {
                                            if (isOpaqueSolidOccluder(grid[gIdx - 1])
                                                    && isOpaqueSolidOccluder(grid[gIdx + 1])
                                                    && isOpaqueSolidOccluder(grid[gIdx - dim])
                                                    && isOpaqueSolidOccluder(grid[gIdx + dim])
                                                    && isOpaqueSolidOccluder(grid[gIdx - dim * dim])
                                                    && isOpaqueSolidOccluder(grid[gIdx + dim * dim])) {
                                                continue;
                                            }
                                            if (worldY < seaLevel - 4
                                                    && isSolidOrWater(grid[gIdx - 1])
                                                    && isSolidOrWater(grid[gIdx + 1])
                                                    && isSolidOrWater(grid[gIdx - dim])
                                                    && isSolidOrWater(grid[gIdx + dim])
                                                    && isSolidOrWater(grid[gIdx - dim * dim])
                                                    && isSolidOrWater(grid[gIdx + dim * dim])) {
                                                continue;
                                            }
                                        }
                                    }

                                    final int matClass = mapMatClass(cur);
                                    final int cellXRel = (x * xzStep) >> 4;
                                    final OrionVoxelLodMesher.Chunk3DData cellChunk =
                                            (cellXRel >= 0 && cellXRel < chunksPerSide && cellZRel >= 0 && cellZRel < chunksPerSide)
                                                    ? chunks[cellZRel * chunksPerSide + cellXRel] : null;
                                    final int cGrass = (cellChunk != null) ? cellChunk.grassRgb
                                            : ((fallbackGrassRgb32 != null && fallbackGrassRgb32[cellIdx2d] != 0) ? fallbackGrassRgb32[cellIdx2d] : grassRgb);
                                    final int cFoliage = (cellChunk != null) ? cellChunk.foliageRgb
                                            : ((fallbackFoliageRgb32 != null && fallbackFoliageRgb32[cellIdx2d] != 0) ? fallbackFoliageRgb32[cellIdx2d] : foliageRgb);
                                    final int cWater = (cellChunk != null) ? cellChunk.waterRgb
                                            : ((fallbackWaterRgb32 != null && fallbackWaterRgb32[cellIdx2d] != 0) ? fallbackWaterRgb32[cellIdx2d] : waterRgb);

                                    // 原木/柱状方块（top==bottom!=side 且无群系染色）优先取树皮/侧纹，避免树干贴成顶面年轮
                                    final boolean useSideAsPrimary = cur.sideTile() >= 0
                                            && cur.sideTile() != cur.topTile()
                                            && cur.topTile() == cur.bottomTile()
                                            && cur.tintMode() == OrionLodBlockAtlas.TINT_NONE;
                                    final int rawTile = useSideAsPrimary
                                            ? cur.sideTile()
                                            : (cur.topTile() >= 0 ? cur.topTile() : cur.sideTile());
                                    final int tintOrRgb = resolveTintForTile(cur, rawTile, cGrass, cFoliage, cWater);

                                    final int aux4;
                                    if (matClass == 1) {
                                        int wy = y - 1;
                                        int waterVox = 1;
                                        while (wy >= 0 && waterVox < 16
                                                && grid[(wy * dim + z) * dim + x].materialByte() == OrionLodBlockAtlas.MAT_WATER) {
                                            waterVox++;
                                            wy--;
                                        }
                                        final int depthBlocks = (wy < 0) ? Math.max(waterVox * yStep, 16) : (waterVox * yStep);
                                        // 细化浅水区深度档位：1 格浅滩编码为 0（对齐近场 1m 浅滩青绿透射）
                                        aux4 = (depthBlocks <= 1) ? 0
                                                : ((depthBlocks <= 2) ? 1
                                                : ((depthBlocks <= 4) ? 2
                                                : ((depthBlocks <= 8) ? 4
                                                : ((depthBlocks <= 15) ? 8 : 12))));
                                        flags |= 1;
                                    } else if (matClass == 4) {
                                        aux4 = 15;
                                        flags |= 2;
                                    } else {
                                        if (matClass == 2) {
                                            flags |= 4;
                                        }
                                        int bl = gridLight[gIdx] & 15;
                                        if (x > 0) bl = Math.max(bl, gridLight[gIdx - 1] & 15);
                                        if (x < 31) bl = Math.max(bl, gridLight[gIdx + 1] & 15);
                                        if (z > 0) bl = Math.max(bl, gridLight[gIdx - dim] & 15);
                                        if (z < 31) bl = Math.max(bl, gridLight[gIdx + dim] & 15);
                                        if (y < 31) bl = Math.max(bl, gridLight[gIdx + dim * dim] & 15);

                                        if (bl >= 5) {
                                            int fam = gridLightColor[gIdx];
                                            if (fam < 0 && cellChunk != null) {
                                                fam = cellChunk.dominantLightFamily;
                                            }
                                            if (fam < 0 || fam >= 7) {
                                                fam = 0;
                                            }
                                            aux4 = (bl >= 10) ? (8 + fam) : (1 + fam);
                                        } else {
                                            aux4 = 0;
                                        }
                                    }

                                    final int skyAo4 = (matClass == 1 || matClass == 4)
                                            ? 15
                                            : computeVoxelSkyAo4(skyHorizonY, x, z, worldY, xzStep);

                                    final int subIdx = ((lz >> 2) << 2) | ((ly >> 2) << 1) | (lx >> 2);
                                    final int bitIdx = ((lz & 3) << 4) | ((ly & 3) << 2) | (lx & 3);
                                    subMasks[subIdx] |= (1L << bitIdx);
                                    brickMats[(subIdx << 6) | bitIdx] = packVoxelMat(rawTile, tintOrRgb, matClass, aux4, skyAo4);

                                    if (lx < minX) minX = lx;
                                    if (ly < minY) minY = ly;
                                    if (lz < minZ) minZ = lz;
                                    if (lx + 1 > maxX) maxX = lx + 1;
                                    if (ly + 1 > maxY) maxY = ly + 1;
                                    if (lz + 1 > maxZ) maxZ = lz + 1;
                                    kept++;
                                }
                            }
                        }

                        if (kept > 0) {
                            emitBrick(bx, brickY, bz, minX, minY, minZ, maxX, maxY, maxZ, flags);
                        }
                    }
                }
            }
        }

        /**
         * 从 L2–L4 的 32×32 高度场与材质数组直接构建带悬崖裙边封缝的 8×8×8 表层 Brick。
         */
        public ColumnBricks buildFromSurfaceGrid(
                int xzStep,
                int[] topY,
                int[] tileIdArr,
                int[] rgbArr,
                byte[] matIdArr,
                byte[] wdArr,
                int[] sideTileArr,
                int[] sideRgbArr, OrionMcaChunkDecoder.DecodedChunk[] sources, int[] night,
                OrionLodVertical vertical
        ) {
            vertical.beginBuild();
            reset();
            final int dim = 32;

            final int[] cellTop = new int[1024];
            final int[] cellBot = new int[1024];
            final int[] flux = new int[8];
            for (int z = 0; z < dim; z++) {
                for (int x = 0; x < dim; x++) {
                    final int idx = (z << 5) | x;
                    final int ty = topY[idx];
                    if (ty <= -32000) {
                        cellTop[idx] = Integer.MIN_VALUE;
                        cellBot[idx] = Integer.MAX_VALUE;
                        continue;
                    }
                    final int topVox = ty - 1;
                    cellTop[idx] = topVox;
                    if (matIdArr[idx] == 1) {
                        cellBot[idx] = topVox;
                        vertical.water();
                        continue;
                    }
                    int botVox = topVox;
                    if (x == 0 || x == dim - 1 || z == 0 || z == dim - 1) {
                        // Seal height differences at coarse region edges without thickening water.
                        botVox = Math.min(botVox, topVox - (xzStep >= 32 ? xzStep / 4 : 2));
                    }
                    if (x > 0 && topY[idx - 1] > -32000) botVox = Math.min(botVox, topY[idx - 1] - 1);
                    if (x + 1 < dim && topY[idx + 1] > -32000) botVox = Math.min(botVox, topY[idx + 1] - 1);
                    if (z > 0 && topY[idx - dim] > -32000) botVox = Math.min(botVox, topY[idx - dim] - 1);
                    if (z + 1 < dim && topY[idx + dim] > -32000) botVox = Math.min(botVox, topY[idx + dim] - 1);
                    if (topVox - botVox > 64) {
                        botVox = topVox - 64;
                    }
                    cellBot[idx] = vertical.resolve(idx, xzStep, topVox, botVox);
                }
            }

            vertical.finishScan();
            for (int bz = 0; bz < 4; bz++) {
                final int z0 = bz * 8;
                for (int bx = 0; bx < 4; bx++) {
                    final int x0 = bx * 8;

                    int tileMinY = Integer.MAX_VALUE;
                    int tileMaxY = Integer.MIN_VALUE;
                    for (int lz = 0; lz < 8; lz++) {
                        final int row = (z0 + lz) << 5;
                        for (int lx = 0; lx < 8; lx++) {
                            final int idx = row | (x0 + lx);
                            if (cellTop[idx] != Integer.MIN_VALUE) {
                                if (cellBot[idx] < tileMinY) tileMinY = cellBot[idx];
                                if (cellTop[idx] > tileMaxY) tileMaxY = cellTop[idx];
                            }
                        }
                    }
                    if (tileMinY > tileMaxY) {
                        continue;
                    }

                    final int minBrickY = Math.floorDiv(tileMinY, 8);
                    final int maxBrickY = Math.floorDiv(tileMaxY, 8);

                    for (int brickY = minBrickY; brickY <= maxBrickY; brickY++) {
                        final int yBase = brickY * 8;
                        Arrays.fill(flux, 0);
                        int strongest = 0;
                        Arrays.fill(subMasks, 0L);
                        int minX = 8, minY = 8, minZ = 8;
                        int maxX = 0, maxY = 0, maxZ = 0;
                        int flags = 0;
                        int kept = 0;

                        for (int lz = 0; lz < 8; lz++) {
                            final int z = z0 + lz;
                            final int row = z << 5;
                            for (int lx = 0; lx < 8; lx++) {
                                final int x = x0 + lx;
                                final int idx = row | x;
                                final int cTop = cellTop[idx];
                                if (cTop == Integer.MIN_VALUE) {
                                    continue;
                                }
                                final int cBot = cellBot[idx];
                                final int segBot = Math.max(cBot, yBase);
                                final int segTop = Math.min(cTop, yBase + 7);
                                if (segBot > segTop) {
                                    continue;
                                }

                                OrionLodVertical.Profile profile = vertical.profiles[idx];
                                int upperBot = segBot;
                                if (profile != null) {
                                    // Emit the lower layers with their own materials. Keep air
                                    // out of masks, AABBs, facade shading and roof light summaries.
                                    while (upperBot <= segTop) {
                                        int packed = profile.rows[cTop - upperBot];
                                        if (packed == OrionLodVertical.TOP) break;
                                        if (packed != 0) {
                                            int ly = upperBot - yBase;
                                            int sub = ((lz >> 2) << 2) | ((ly >> 2) << 1) | (lx >> 2);
                                            int bit = ((lz & 3) << 4) | ((ly & 3) << 2) | (lx & 3);
                                            subMasks[sub] |= 1L << bit;
                                            brickMats[(sub << 6) | bit] = packed;
                                            int cls = (packed >>> 23) & 7;
                                            flags |= cls == 1 ? 1 : cls == 4 ? 2 : cls == 2 ? 4 : 0;
                                            minX = Math.min(minX, lx);
                                            minY = Math.min(minY, ly);
                                            minZ = Math.min(minZ, lz);
                                            maxX = Math.max(maxX, lx + 1);
                                            maxY = Math.max(maxY, ly + 1);
                                            maxZ = Math.max(maxZ, lz + 1);
                                            profile.mark(upperBot);
                                            kept++;
                                        }
                                        upperBot++;
                                    }
                                    if (upperBot > segTop) continue;
                                }
                                final int mId = matIdArr[idx] & 7;
                                if (mId == 0 && night[idx] != 0) {
                                    // Each horizontal cell contributes once per occupied vertical half.
                                    int q = ((lz >> 2) << 2) | (lx >> 2);
                                    int energy = night[idx] & 255;
                                    if (upperBot < yBase + 4) flux[q] += energy;
                                    if (segTop >= yBase + 4) flux[q + 2] += energy;
                                    if (energy > (strongest & 255)) strongest = night[idx];
                                }
                                final int aux4 = wdArr[idx] & 15;
                                final int topTile = tileIdArr[idx];
                                int topRgb = rgbArr[idx] & 0xFFFFFF;
                                int effTopTile = (topTile >= 0 && topTile < NO_TILE_SENTINEL) ? topTile : NO_TILE_SENTINEL;
                                if (effTopTile == NO_TILE_SENTINEL && topTile >= 0 && topTile < OrionLodBlockAtlas.MAX_TILES) {
                                    final int avg = OrionLodBlockAtlas.getTileAvgRgb(topTile);
                                    if (avg >= 0) {
                                        topRgb = multiplyRgb(avg, topRgb);
                                    }
                                }

                                final int sTile = sideTileArr[idx];
                                int sRgb = sideRgbArr[idx] & 0xFFFFFF;
                                int effSideTile = (sTile >= 0 && sTile < NO_TILE_SENTINEL) ? sTile : NO_TILE_SENTINEL;
                                if (effSideTile == NO_TILE_SENTINEL && sTile >= 0 && sTile < OrionLodBlockAtlas.MAX_TILES) {
                                    final int avg = OrionLodBlockAtlas.getTileAvgRgb(sTile);
                                    if (avg >= 0) {
                                        sRgb = multiplyRgb(avg, sRgb);
                                    }
                                }
                                final int sMat = (mId == 4) ? 4 : 0;
                                final int sAux = (sMat == 4) ? 15 : aux4;

                                // 为 L2–L4 极远地形补齐真实 8 方向山谷天际线 AO，消除远山发白发平
                                final int topSkyAo4 = (mId == 1 || mId == 4)
                                        ? 15
                                        : computeVoxelSkyAo4(topY, x, z, cTop, Math.max(1, xzStep));
                                final int sideSkyAo4 = (sMat == 4) ? 15 : Math.min(12, topSkyAo4);
                                final int topPacked = packVoxelMat(effTopTile, topRgb, mId, aux4, topSkyAo4);
                                final int sidePacked = packVoxelMat(effSideTile, sRgb, sMat, sAux, sideSkyAo4);

                                if (mId == 1) flags |= 1;
                                else if (mId == 4) flags |= 2;
                                else if (mId == 2) flags |= 4;

                                for (int wy = upperBot; wy <= segTop; wy++) {
                                    if (profile != null) profile.mark(wy);
                                    final int ly = wy - yBase;
                                    final int subIdx = ((lz >> 2) << 2) | ((ly >> 2) << 1) | (lx >> 2);
                                    final int bitIdx = ((lz & 3) << 4) | ((ly & 3) << 2) | (lx & 3);
                                    subMasks[subIdx] |= (1L << bitIdx);
                                    int packed = (wy == cTop) ? topPacked : sidePacked;
                                    if (wy < cTop && mId == 0 && effSideTile == NO_TILE_SENTINEL
                                            && sources[idx] != null && xzStep >= 4) {
                                        int faces = (x > 0 && cellTop[idx - 1] < wy ? 1 : 0)
                                                | (x < 31 && cellTop[idx + 1] < wy ? 2 : 0)
                                                | (z > 0 && cellTop[idx - 32] < wy ? 4 : 0)
                                                | (z < 31 && cellTop[idx + 32] < wy ? 8 : 0);
                                        if (faces != 0) {
                                            int wall = sources[idx].facadeSample((x * xzStep) & 15, (z * xzStep) & 15,
                                                    Math.min(16, xzStep), wy, faces);
                                            if (wall >= 0) {
                                                int wallMat = (wall & OrionMcaChunkDecoder.FACADE_GLASS) != 0 ? 3 : sMat;
                                                packed = packVoxelMat(NO_TILE_SENTINEL, wall & 0xFFFFFF, wallMat, sAux, sideSkyAo4);
                                            }
                                        }
                                    }
                                    brickMats[(subIdx << 6) | bitIdx] = packed;
                                    if (lx < minX) minX = lx;
                                    if (ly < minY) minY = ly;
                                    if (lz < minZ) minZ = lz;
                                    if (lx + 1 > maxX) maxX = lx + 1;
                                    if (ly + 1 > maxY) maxY = ly + 1;
                                    if (lz + 1 > maxZ) maxZ = lz + 1;
                                    kept++;
                                }
                            }
                        }

                        if (kept > 0) {
                            // Bounds use 18 bits, flags use 3. Carry eight 2-bit density
                            // tiers and one 3-bit family without enlarging the brick ABI.
                            int summary = ((strongest >>> 8) & 7) << 16;
                            for (int q = 0; q < 8; q++) {
                                int tier = flux[q] >= 96 ? 3 : flux[q] >= 16 ? 2 : flux[q] > 0 ? 1 : 0;
                                summary |= tier << (q * 2);
                            }
                            emitBrick(bx, brickY, bz, minX, minY, minZ, maxX, maxY, maxZ,
                                    flags | ((summary >>> 14) << 3));
                            metaBuf[metaPos - 2] |= (byte) (summary << 2);
                            metaBuf[metaPos - 1] = (byte) (summary >>> 6);
                        }
                    }
                }
            }
            ColumnBricks result = finish();
            vertical.finishBuild(result.voxelMats().length, result.brickCount());
            return result;
        }
    }

    private static void writeShortLE(byte[] dst, int off, int v) {
        dst[off] = (byte) (v & 0xFF);
        dst[off + 1] = (byte) ((v >>> 8) & 0xFF);
    }

    private static void writeIntLE(byte[] dst, int off, int v) {
        dst[off] = (byte) (v & 0xFF);
        dst[off + 1] = (byte) ((v >>> 8) & 0xFF);
        dst[off + 2] = (byte) ((v >>> 16) & 0xFF);
        dst[off + 3] = (byte) ((v >>> 24) & 0xFF);
    }

    private static void writeLongLE(byte[] dst, int off, long v) {
        dst[off] = (byte) (v & 0xFFL);
        dst[off + 1] = (byte) ((v >>> 8) & 0xFFL);
        dst[off + 2] = (byte) ((v >>> 16) & 0xFFL);
        dst[off + 3] = (byte) ((v >>> 24) & 0xFFL);
        dst[off + 4] = (byte) ((v >>> 32) & 0xFFL);
        dst[off + 5] = (byte) ((v >>> 40) & 0xFFL);
        dst[off + 6] = (byte) ((v >>> 48) & 0xFFL);
        dst[off + 7] = (byte) ((v >>> 56) & 0xFFL);
    }
}
