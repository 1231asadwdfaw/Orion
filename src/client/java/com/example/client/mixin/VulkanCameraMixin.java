// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.mixin;

import com.example.vulkan.NativeVulkan;
import com.example.client.RRFovState;
import com.example.client.config.RTXSettingsConfig;
import net.minecraft.client.Camera;
import net.minecraft.client.DeltaTracker;
import net.minecraft.client.Minecraft;
import net.minecraft.client.renderer.GameRenderer;
import net.minecraft.client.renderer.state.GameRenderState;
import net.minecraft.client.renderer.state.level.CameraRenderState;
import net.minecraft.core.BlockPos;
import net.minecraft.tags.FluidTags;
import net.minecraft.world.level.Level;
import net.minecraft.world.level.levelgen.Heightmap;
import net.minecraft.world.level.material.FluidState;
import net.minecraft.world.phys.Vec3;
import com.example.client.EntityRtCapture;
import org.joml.Matrix4f;
import org.joml.Matrix4fc;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.Shadow;
import org.spongepowered.asm.mixin.injection.At;
import com.example.client.ClientWeather;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

@Mixin(GameRenderer.class)
public class VulkanCameraMixin {

    @Shadow
    private Minecraft minecraft;

    @Shadow
    private GameRenderState gameRenderState;

    @Shadow
    private Camera mainCamera;

    @Shadow
    private void bobHurt(CameraRenderState cameraState, com.mojang.blaze3d.vertex.PoseStack poseStack) {}

    @Shadow
    private void bobView(CameraRenderState cameraState, com.mojang.blaze3d.vertex.PoseStack poseStack) {}

    private final float[] viewInvArray = new float[16];
    private final float[] projInvArray = new float[16];
    private final float[] viewRotArray = new float[16];

    // Interpolate only observed one-tick clock steps. Sleep, /time and a
    // stopped daylight cycle must not extrapolate the End sky.
    private long orionEndGameTick = Long.MIN_VALUE;
    private long orionEndClock;
    private boolean orionEndClockStep;

    private final Matrix4f tempViewInv = new Matrix4f();
    private final Matrix4f tempProjInv = new Matrix4f();
    private final Matrix4f tempView = new Matrix4f();
    private final Matrix4f rotInv = new Matrix4f();
    private final com.mojang.blaze3d.vertex.PoseStack bobPoseStack = new com.mojang.blaze3d.vertex.PoseStack();
    private final Matrix4f bobMatrix = new Matrix4f();
    private final Matrix4f bobInv = new Matrix4f();
    // 2026-12-06 原版反胃 / 下界传送门的画面扭曲（见 onRenderLevel 里 nauseaWarpInv 的注释）。
    // 回退：改 false ⇒ viewInverse 与改动前逐位一致。
    private static final boolean NAUSEA_WARP_ENABLED = true;
    private static final org.joml.Vector3fc NAUSEA_WARP_AXIS = new org.joml.Vector3f(
            0.0f, net.minecraft.util.Mth.SQRT_OF_TWO / 2.0f, net.minecraft.util.Mth.SQRT_OF_TWO / 2.0f);
    private final Matrix4f nauseaWarpInv = new Matrix4f();
    // 2026-12-06 镜头效果状态（自动对焦 / 热浪 / 雨镜），逐帧平滑
    private float camFxFocusSmooth = 24.0f;
    private float camFxHeatSmooth = 0.0f;
    private long netherSampleTick = Long.MIN_VALUE;
    private int netherGridX, netherGridZ;

    private void orion$sampleNether(net.minecraft.client.multiplayer.ClientLevel level, BlockPos eye) {
        if (!Level.NETHER.equals(level.dimension())) {
            if (netherSampleTick != Long.MIN_VALUE) NativeVulkan.setNetherFog(0, 0);
            netherSampleTick = Long.MIN_VALUE;
            return;
        }
        int gx = eye.getX() >> 3, gz = eye.getZ() >> 3;
        long tick = level.getGameTime();
        if (gx == netherGridX && gz == netherGridZ && tick >= netherSampleTick
                && netherSampleTick != Long.MIN_VALUE && tick - netherSampleTick < 5) return;
        netherGridX = gx;
        netherGridZ = gz;
        netherSampleTick = tick;
        var probe = new BlockPos.MutableBlockPos();
        // A world-aligned 4x4 mask of exposed vanilla Nether lava sea samples.
        int mask = 0;
        for (int i = 0; i < 16; ++i) {
            probe.set((gx + (i & 3) - 1) * 8 + 4, 31, (gz + (i >> 2) - 1) * 8 + 4);
            if (level.getFluidState(probe).is(FluidTags.LAVA) && level.isEmptyBlock(probe.above()))
                mask |= 1 << i;
        }
        // 25 samples fit four 5-bit counters. Unmatched biomes use Nether wastes.
        int crimson = 0, warped = 0, soul = 0, basalt = 0;
        for (int z = -8; z <= 8; z += 4) for (int x = -8; x <= 8; x += 4) {
            var biome = level.getBiome(probe.set(eye.getX()+x, eye.getY(), eye.getZ()+z));
            if (biome.is(net.minecraft.world.level.biome.Biomes.CRIMSON_FOREST)) ++crimson;
            else if (biome.is(net.minecraft.world.level.biome.Biomes.WARPED_FOREST)) ++warped;
            else if (biome.is(net.minecraft.world.level.biome.Biomes.SOUL_SAND_VALLEY)) ++soul;
            else if (biome.is(net.minecraft.world.level.biome.Biomes.BASALT_DELTAS)) ++basalt;
        }
        // Upper byte: 4-bit density increase and one nearby vertical boundary.
        // 1..8 = roof in 2-block steps, 9..15 = soul sand floor in single steps.
        boolean valley = soul >= 13;
        int layer = 0;
        for (int i=1; i<=(valley ? 7 : 16); ++i) {
            probe.set(eye.getX(), eye.getY() + (valley ? -i : i), eye.getZ());
            if (level.getBlockState(probe).isSolidRender()) {
                layer = valley ? 8+i : (i+1)/2;
                break;
            }
        }
        float storm = basalt == 0 ? 0 : com.example.client.AmbientParticles.ashGust(tick,eye.getX(),eye.getZ());
        int density = Math.round((crimson + 2*warped + soul + (4+2*storm)*basalt) * 0.1f);
        NativeVulkan.setNetherFog(mask | (density << 16) | (layer << 20),
                crimson | (warped << 5) | (soul << 10) | (basalt << 15));
    }

    private float camFxWetSmooth = 0.0f;
    private float camFxLavaProbe = 0.0f;
    private long camFxLavaProbeAt = 0L;
    private long camFxLastUpdateNanos = 0L;
    private boolean camFxStateZeroed = false;
    private final float[] handRotationArray = new float[16];

    private int frameCount = 0;

    private final com.example.client.WaterEntityWakes waterEntityWakes =
            new com.example.client.WaterEntityWakes();

    // 2026-11-21 水体掩码：玩家周围 48×48 块在水面 Y 平面逐块查流体
    // 2026-11-22 Round 2：升级为 48×48 RGBA8（RGB = BiomeColors.getAverageWaterColor，
    // A = 水体掩码 255/0），静止 ≥250ms 或玩家块/水面变动才重扫上传。
    private static final int WATER_SIM_MASK_EXTENT = 48;
    private static final int WATER_SIM_MASK_MOVE_MIN_BLOCKS = 2;
    private static final long WATER_SIM_MASK_MOVE_INTERVAL_NANOS = 100_000_000L;
    private static final int WATER_SIM_MASK_COARSE_STEP = 4;
    private static final int WATER_SIM_MASK_TILE_COUNT =
            WATER_SIM_MASK_EXTENT / WATER_SIM_MASK_COARSE_STEP;
    private static final int WATER_SIM_MASK_COARSE_GRID =
            WATER_SIM_MASK_TILE_COUNT + 1;
    private final byte[] waterSimMaskData =
            new byte[WATER_SIM_MASK_EXTENT * WATER_SIM_MASK_EXTENT * 4];
    private final boolean[] waterSimTileHasWater =
            new boolean[WATER_SIM_MASK_TILE_COUNT * WATER_SIM_MASK_TILE_COUNT];
    private final boolean[] waterSimCornerNeeded =
            new boolean[WATER_SIM_MASK_COARSE_GRID * WATER_SIM_MASK_COARSE_GRID];
    private final int[] waterSimCoarseR =
            new int[WATER_SIM_MASK_COARSE_GRID * WATER_SIM_MASK_COARSE_GRID];
    private final int[] waterSimCoarseG =
            new int[WATER_SIM_MASK_COARSE_GRID * WATER_SIM_MASK_COARSE_GRID];
    private final int[] waterSimCoarseB =
            new int[WATER_SIM_MASK_COARSE_GRID * WATER_SIM_MASK_COARSE_GRID];
    private final int[] waterSimSmoothR =
            new int[WATER_SIM_MASK_COARSE_GRID * WATER_SIM_MASK_COARSE_GRID];
    private final int[] waterSimSmoothG =
            new int[WATER_SIM_MASK_COARSE_GRID * WATER_SIM_MASK_COARSE_GRID];
    private final int[] waterSimSmoothB =
            new int[WATER_SIM_MASK_COARSE_GRID * WATER_SIM_MASK_COARSE_GRID];
    private final BlockPos.MutableBlockPos waterSimMaskCursor =
            new BlockPos.MutableBlockPos();
    // Direct-mapped cache of world-aligned samples. Scrolling refreshes
    // only newly exposed rows/columns, plus a periodic loaded-chunk check.
    private final long[] swellSampleKeys = new long[WATER_SIM_MASK_EXTENT * WATER_SIM_MASK_EXTENT];
    private final byte[] swellSampleKinds = new byte[WATER_SIM_MASK_EXTENT * WATER_SIM_MASK_EXTENT];
    private long nextSwellRefresh;
    private long lastWaterSimMaskUploadNanos = 0L;
    private int lastWaterSimMaskPlayerX = Integer.MIN_VALUE;
    private int lastWaterSimMaskPlayerZ = Integer.MIN_VALUE;
    private float lastWaterSimMaskSurfaceY = Float.NaN;

    private static final boolean RTX_DEBUG =
            Boolean.getBoolean("rtx.debug");

    private Boolean lastLoadFinished = null;
    private Boolean lastAdvanceGameTime = null;
    private Boolean lastLevelPresent = null;
    private Boolean lastReady = null;
    private BlockPos cachedWaterSurfaceProbeBlock = null;
    private float cachedWaterSurfaceY = 0.0f;

    /**
     * Returns the actual top surface of the connected water column containing
     * the real player.  Camera position is intentionally never consulted: in
     * third person the simulation must remain attached to the entity.
     */
    private float findPlayerWaterSurfaceY(Vec3 playerPosition) {
        if (this.minecraft == null || this.minecraft.level == null ||
                this.minecraft.player == null ||
                !this.minecraft.player.isInWater()) {
            cachedWaterSurfaceProbeBlock = null;
            return (float) playerPosition.y;
        }

        BlockPos playerBlock = BlockPos.containing(playerPosition);
        if (playerBlock.equals(cachedWaterSurfaceProbeBlock)) {
            return cachedWaterSurfaceY;
        }

        BlockPos cursor = playerBlock;
        FluidState state = this.minecraft.level.getFluidState(cursor);

        if (!state.is(FluidTags.WATER)) {
            cursor = cursor.below();
            state = this.minecraft.level.getFluidState(cursor);
        }

        if (!state.is(FluidTags.WATER)) {
            cachedWaterSurfaceProbeBlock = playerBlock;
            cachedWaterSurfaceY = (float) playerPosition.y;
            return (float) playerPosition.y;
        }

        BlockPos topWaterBlock = cursor;
        FluidState topWaterState = state;

        for (int step = 0; step < 128; ++step) {
            BlockPos above = topWaterBlock.above();
            FluidState aboveState = this.minecraft.level.getFluidState(above);
            if (!aboveState.is(FluidTags.WATER)) {
                break;
            }
            topWaterBlock = above;
            topWaterState = aboveState;
        }

        cachedWaterSurfaceProbeBlock = playerBlock;
        cachedWaterSurfaceY = topWaterBlock.getY() +
                topWaterState.getHeight(this.minecraft.level, topWaterBlock);
        return cachedWaterSurfaceY;
    }

    /**
     * 2026-11-16 焦散近水门探针：回答"玩家附近有没有水面"。
     *
     * 旧行为：玩家不在水里时 {@link #findPlayerWaterSurfaceY} 返回 playerY ——
     * 无信息量，后端 {@code playerY - waterSurfaceY} 的近水判据两向都错：
     * 站海边（从未下水，surfaceY 冻结在 0）焦散图一张不生成；游过泳再走进
     * 沙漠（surfaceY 冻结在旧水面）焦散图照跑纯浪费。
     *
     * 现在玩家不在水里时：96 格水平半径（= 后端焦散消费距离
     * WATER_CAUSTIC_MAX_DISTANCE）步长 8 的网格，在玩家高度向下 32 格、
     * 向上 8 格的垂直带里找水柱顶面；找到喂真实顶面 Y（海边 ΔY≈0 ⇒ 门开），
     * 找不到喂 playerY - 1000 哨兵（|ΔY| = 1000 > 32 ⇒ 门关）。500ms 缓存。
     * 玩家在水里时不走这里（走 findPlayerWaterSurfaceY，门判据也短路）。
     * 回退 = 把调用处改回 findPlayerWaterSurfaceY(playerPosition)。
     */
    private static final boolean NEAREST_WATER_SURFACE_PROBE = true;
    private static final int NEARBY_WATER_RING_HALF_EXTENT = 24;
    private static final int NEARBY_WATER_RING_STEP = 2;
    private static final int NEARBY_WATER_RING_UP_BLOCKS = 6;
    private static final int NEARBY_WATER_RING_DOWN_BLOCKS = 16;
    private static final int NEARBY_WATER_PROBE_HALF_EXTENT = 96;
    private static final int NEARBY_WATER_PROBE_STEP = 12;
    private static final int NEARBY_WATER_PROBE_UP_BLOCKS = 8;
    private static final int NEARBY_WATER_PROBE_DOWN_BLOCKS = 32;
    private static final long NEARBY_WATER_PROBE_INTERVAL_NANOS = 250_000_000L;
    private static final long NEARBY_WATER_PROBE_DRY_INTERVAL_NANOS = 500_000_000L;
    private java.lang.ref.WeakReference<net.minecraft.client.multiplayer.ClientLevel> waterProbeLevel =
            new java.lang.ref.WeakReference<>(null);
    private Vec3 lastWaterProbePosition;
    private long lastNearbyWaterProbeNanos = 0L;
    private float cachedNearbyWaterSurfaceY = 0.0f;
    private boolean cachedNearbyWaterValid = false;
    private boolean cachedNearbyWaterFound = false;
    private final BlockPos.MutableBlockPos nearbyWaterProbeCursor =
            new BlockPos.MutableBlockPos();
    private final BlockPos.MutableBlockPos nearbyWaterClimbCursor =
            new BlockPos.MutableBlockPos();

    private boolean lastProbedWaterIsSource = false;

    private float probeColumnWaterSurfaceY(
            Level level, int x, int z, int yTop, int yBottom, int dyStep, float playerY) {
        for (int y = yTop; y >= yBottom; y -= dyStep) {
            nearbyWaterProbeCursor.set(x, y, z);
            FluidState state = level.getFluidState(nearbyWaterProbeCursor);
            if (!state.is(FluidTags.WATER)) {
                continue;
            }
            int topY = y;
            FluidState topState = state;
            for (int climb = 0; climb < 64; ++climb) {
                nearbyWaterClimbCursor.set(x, topY + 1, z);
                FluidState above = level.getFluidState(nearbyWaterClimbCursor);
                if (!above.is(FluidTags.WATER)) {
                    break;
                }
                ++topY;
                topState = above;
            }
            nearbyWaterClimbCursor.set(x, topY, z);
            float surfaceY = topY + topState.getHeight(level, nearbyWaterClimbCursor);
            if (Math.abs(surfaceY - playerY) <= 32.0f) {
                lastProbedWaterIsSource = topState.isSource();
                return surfaceY;
            }
            // Water column surface is too far vertically from player; stop climbing this column.
            break;
        }
        lastProbedWaterIsSource = false;
        return Float.NaN;
    }

    private double waterCandidateScore(
            int dx, int dz, float surfaceY, float playerY, boolean isSource) {
        double dySurf = surfaceY - playerY;
        double score = dx * (double) dx + dz * (double) dz + dySurf * dySurf;
        if (!isSource) {
            score += 16.0;
        }
        if (!Float.isNaN(lastWaterSimMaskSurfaceY)
                && Math.abs(surfaceY - lastWaterSimMaskSurfaceY) <= 0.25f) {
            score -= 64.0;
        }
        return score;
    }

    private float findNearbyWaterSurfaceY(Vec3 playerPosition) {
        long now = System.nanoTime();
        long cooldown = cachedNearbyWaterFound
                ? NEARBY_WATER_PROBE_INTERVAL_NANOS
                : NEARBY_WATER_PROBE_DRY_INTERVAL_NANOS;
        if (cachedNearbyWaterValid && now - lastNearbyWaterProbeNanos < cooldown) {
            return cachedNearbyWaterSurfaceY;
        }
        lastNearbyWaterProbeNanos = now;
        lastWaterProbePosition = playerPosition;
        cachedNearbyWaterValid = true;
        cachedNearbyWaterFound = false;
        // 默认哨兵：没找到水 ⇒ 后端 |playerY - surfaceY| = 1000 > 32 ⇒ 门关。
        cachedNearbyWaterSurfaceY = (float) playerPosition.y - 1000.0f;

        if (this.minecraft == null || this.minecraft.level == null) {
            return cachedNearbyWaterSurfaceY;
        }

        BlockPos playerBlock = BlockPos.containing(playerPosition);
        int px = playerBlock.getX();
        int py = playerBlock.getY();
        int pz = playerBlock.getZ();

        if (NEAREST_WATER_SURFACE_PROBE) {
            final float playerY = (float) playerPosition.y;
            final Level level = this.minecraft.level;

            // 时域快路径：沿用上一帧水面的 9 点十字探针（<= 9 次查询），命中同一水域即秒返。
            if (!Float.isNaN(lastWaterSimMaskSurfaceY)
                    && Math.abs(lastWaterSimMaskSurfaceY - playerY) <= 32.0f) {
                final int yHintFloor = (int) Math.floor(lastWaterSimMaskSurfaceY);
                final int yHintTop = yHintFloor + 1;
                final int yHintBottom = yHintFloor - 1;
                final int[] hintOffsets = { 0, -8, 8 };
                double bestHintScore = Double.MAX_VALUE;
                float bestHintY = Float.NaN;
                for (int oz : hintOffsets) {
                    for (int ox : hintOffsets) {
                        if (ox != 0 && oz != 0) {
                            continue;
                        }
                        float s = probeColumnWaterSurfaceY(
                                level, px + ox, pz + oz, yHintTop, yHintBottom, 1, playerY);
                        if (!Float.isNaN(s) && Math.abs(s - lastWaterSimMaskSurfaceY) <= 0.5f) {
                            double score = waterCandidateScore(
                                    ox, oz, s, playerY, lastProbedWaterIsSource);
                            if (score < bestHintScore) {
                                bestHintScore = score;
                                bestHintY = s;
                            }
                        }
                    }
                }
                if (!Float.isNaN(bestHintY)) {
                    cachedNearbyWaterSurfaceY = bestHintY;
                    cachedNearbyWaterFound = true;
                    return cachedNearbyWaterSurfaceY;
                }
            }

            final int yRingTop = py + NEARBY_WATER_RING_UP_BLOCKS;
            final int yRingBottom = py - NEARBY_WATER_RING_DOWN_BLOCKS;

            for (int r = 0; r <= NEARBY_WATER_RING_HALF_EXTENT; r += (r < 12 ? 2 : 4)) {
                final int step = (r < 12) ? 2 : 4;
                boolean foundInRing = false;
                double bestScore = Double.MAX_VALUE;
                float bestSurfaceY = 0.0f;

                if (r == 0) {
                    float s = probeColumnWaterSurfaceY(level, px, pz, yRingTop, yRingBottom, 2, playerY);
                    if (!Float.isNaN(s)) {
                        cachedNearbyWaterSurfaceY = s;
                        cachedNearbyWaterFound = true;
                        return cachedNearbyWaterSurfaceY;
                    }
                    continue;
                }

                for (int dx = -r; dx <= r; dx += step) {
                    for (int edge = -1; edge <= 1; edge += 2) {
                        int dz = edge * r;
                        float s = probeColumnWaterSurfaceY(
                                level, px + dx, pz + dz, yRingTop, yRingBottom, 2, playerY);
                        if (!Float.isNaN(s)) {
                            double score = waterCandidateScore(
                                    dx, dz, s, playerY, lastProbedWaterIsSource);
                            if (score < bestScore) {
                                bestScore = score;
                                bestSurfaceY = s;
                                foundInRing = true;
                            }
                        }
                    }
                }
                for (int dz = -r + step; dz <= r - step; dz += step) {
                    for (int edge = -1; edge <= 1; edge += 2) {
                        int dx = edge * r;
                        float s = probeColumnWaterSurfaceY(
                                level, px + dx, pz + dz, yRingTop, yRingBottom, 2, playerY);
                        if (!Float.isNaN(s)) {
                            double score = waterCandidateScore(
                                    dx, dz, s, playerY, lastProbedWaterIsSource);
                            if (score < bestScore) {
                                bestScore = score;
                                bestSurfaceY = s;
                                foundInRing = true;
                            }
                        }
                    }
                }

                if (foundInRing) {
                    cachedNearbyWaterSurfaceY = bestSurfaceY;
                    cachedNearbyWaterFound = true;
                    return cachedNearbyWaterSurfaceY;
                }
            }

            final int yFarTop = py + NEARBY_WATER_PROBE_UP_BLOCKS;
            final int yFarBottom = py - NEARBY_WATER_PROBE_DOWN_BLOCKS;
            boolean foundFar = false;
            double bestFarScore = Double.MAX_VALUE;
            float bestFarSurfaceY = 0.0f;
            for (int dz = -NEARBY_WATER_PROBE_HALF_EXTENT;
                    dz <= NEARBY_WATER_PROBE_HALF_EXTENT;
                    dz += NEARBY_WATER_PROBE_STEP) {
                for (int dx = -NEARBY_WATER_PROBE_HALF_EXTENT;
                        dx <= NEARBY_WATER_PROBE_HALF_EXTENT;
                        dx += NEARBY_WATER_PROBE_STEP) {
                    float s = probeColumnWaterSurfaceY(
                            level, px + dx, pz + dz, yFarTop, yFarBottom, 2, playerY);
                    if (!Float.isNaN(s)) {
                        double score = waterCandidateScore(
                                dx, dz, s, playerY, lastProbedWaterIsSource);
                        if (score < bestFarScore) {
                            bestFarScore = score;
                            bestFarSurfaceY = s;
                            foundFar = true;
                        }
                    }
                }
            }
            if (foundFar) {
                cachedNearbyWaterSurfaceY = bestFarSurfaceY;
                cachedNearbyWaterFound = true;
            }
            return cachedNearbyWaterSurfaceY;
        } else {
            for (int dz = -NEARBY_WATER_PROBE_HALF_EXTENT;
                    dz <= NEARBY_WATER_PROBE_HALF_EXTENT;
                    dz += NEARBY_WATER_PROBE_STEP) {
                for (int dx = -NEARBY_WATER_PROBE_HALF_EXTENT;
                        dx <= NEARBY_WATER_PROBE_HALF_EXTENT;
                        dx += NEARBY_WATER_PROBE_STEP) {
                    for (int dy = NEARBY_WATER_PROBE_UP_BLOCKS;
                            dy >= -NEARBY_WATER_PROBE_DOWN_BLOCKS;
                            dy -= 2) {
                        BlockPos probe = new BlockPos(px + dx, py + dy, pz + dz);
                        FluidState state = this.minecraft.level.getFluidState(probe);
                        if (!state.is(FluidTags.WATER)) {
                            continue;
                        }
                        BlockPos topBlock = probe;
                        FluidState topState = state;
                        for (int climb = 0; climb < 64; ++climb) {
                            FluidState above =
                                    this.minecraft.level.getFluidState(topBlock.above());
                            if (!above.is(FluidTags.WATER)) {
                                break;
                            }
                            topBlock = topBlock.above();
                            topState = above;
                        }
                        float surfaceY = topBlock.getY() +
                                topState.getHeight(this.minecraft.level, topBlock);
                        if (Math.abs(surfaceY - (float) playerPosition.y) <= 32.0f) {
                            cachedNearbyWaterSurfaceY = surfaceY;
                            return cachedNearbyWaterSurfaceY;
                        }
                        // 该水柱顶面离玩家太远（悬崖俯瞰等），这一柱不再向上爬
                        break;
                    }
                }
            }
            return cachedNearbyWaterSurfaceY;
        }
    }

    /**
     * The wave field follows the player, while optical medium state follows
     * the actual render camera.  They differ in third-person views.
     */
    private boolean isRenderCameraInWater(Vec3 cameraPosition) {
        if (this.minecraft == null || this.minecraft.level == null) {
            return false;
        }

        BlockPos cameraBlock = BlockPos.containing(cameraPosition);
        FluidState state = this.minecraft.level.getFluidState(cameraBlock);
        if (!state.is(FluidTags.WATER)) {
            return false;
        }

        float fluidSurfaceY = cameraBlock.getY() +
                state.getHeight(this.minecraft.level, cameraBlock);
        return cameraPosition.y < fluidSurfaceY;
    }

    @Inject(method = "extract", at = @At("HEAD"))
    private void onExtractState(
            DeltaTracker deltaTracker,
            boolean advanceGameTime,
            CallbackInfo ci
    ) {
        if (this.minecraft == null) {
            if (RTX_DEBUG) {
                System.out.println(
                        "[WORLD STATE] minecraft=null"
                );
            }
            return;
        }


        boolean loadFinished =
                this.minecraft.isGameLoadFinished();

        boolean levelPresent =
                this.minecraft.level != null;

        boolean ready =
                loadFinished &&
                        advanceGameTime &&
                        levelPresent;


        boolean changed =
                lastLoadFinished == null ||
                        lastAdvanceGameTime == null ||
                        lastLevelPresent == null ||
                        lastReady == null ||
                        lastLoadFinished != loadFinished ||
                        lastAdvanceGameTime != advanceGameTime ||
                        lastLevelPresent != levelPresent ||
                        lastReady != ready;


        if (changed && RTX_DEBUG) {
            System.out.println(
                    "[WORLD STATE]"
                            + " loadFinished=" + loadFinished
                            + " advanceGameTime=" + advanceGameTime
                            + " levelPresent=" + levelPresent
                            + " ready=" + ready
            );
        }


        lastLoadFinished = loadFinished;
        lastAdvanceGameTime = advanceGameTime;
        lastLevelPresent = levelPresent;
        lastReady = ready;


        if (!ready) {
            RRFovState.invalidateCalculatedFov();
        }

        if (NativeVulkan.isLoaded()) {
            NativeVulkan.setInWorld(ready);
        }
    }

    @Inject(method = "renderLevel", at = @At("HEAD"))
    private void onRenderLevel(
            CallbackInfo ci
    ) {
        if (this.gameRenderState == null ||
                this.gameRenderState.levelRenderState == null ||
                this.gameRenderState.levelRenderState.cameraRenderState == null ||
                this.mainCamera == null) {
            return;
        }

        CameraRenderState cameraState =
                this.gameRenderState.levelRenderState.cameraRenderState;

        final com.example.client.bench.CameraPathDriver.Pose replayPose =
                com.example.client.bench.CameraPathDriver.frame(
                        cameraState.pos,
                        this.mainCamera.xRot(),
                        this.mainCamera.yRot());

        Vec3 pos = replayPose == null
                ? cameraState.pos
                : new Vec3(replayPose.x(), replayPose.y(), replayPose.z());

        if ((frameCount % 60) == 0 && RTX_DEBUG) {
            System.out.println(
                    "[PRIMARY ORIGIN]"
                            + " x=" + pos.x
                            + " y=" + pos.y
                            + " z=" + pos.z
            );
        }

        Matrix4fc viewRotationMatrix =
                replayPose == null
                        ? cameraState.viewRotationMatrix
                        : replayPose.viewRotationMatrix();

        Matrix4fc projectionMatrix =
                cameraState.projectionMatrix;



        float cameraNear =
                Camera.PROJECTION_Z_NEAR;


        float cameraFar =
                cameraState.depthFar;


        float settingFovDegrees =
                (float) this.minecraft.options
                        .fov()
                        .get();

        boolean usingCapturedFov =
                RRFovState.hasValidCalculatedFov();

        float effectiveFovDegrees;

        if (usingCapturedFov) {
            effectiveFovDegrees =
                    RRFovState.getCalculatedFovDegrees();
        } else {
            effectiveFovDegrees =
                    settingFovDegrees;
        }

        float cameraFov =
                (float) Math.toRadians(
                        effectiveFovDegrees
                );

        if ((frameCount % 60) == 0 && RTX_DEBUG) {
            System.out.println(
                    "[RR-3.4 FOV FINAL]"
                            + " source="
                            + (usingCapturedFov
                            ? "calculated"
                            : "setting")
                            + " degrees="
                            + effectiveFovDegrees
                            + " radians="
                            + cameraFov
            );
        }


        rotInv.set(viewRotationMatrix).invert();

        if (replayPose == null && this.gameRenderState.optionsRenderState != null) {
            bobPoseStack.last().pose().identity();
            bobPoseStack.last().normal().identity();
            this.bobHurt(cameraState, bobPoseStack);
            if (this.gameRenderState.optionsRenderState.bobView) {
                this.bobView(cameraState, bobPoseStack);
            }
            bobMatrix.set(bobPoseStack.last().pose());
            bobInv.set(bobMatrix).invert();
        } else {
            bobInv.identity();
        }

        // 2026-12-06 原版反胃 / 下界传送门扭曲：原版 GameRenderer.renderLevel 在投影副本上
        // 做 P·Bob·W，W = R(θ)·S(1/h, 1, 1)·R(−θ)（轴 (0, √2/2, √2/2)，θ = spinningEffectAngle）。
        // RT 拿的是 cameraState.projectionMatrix 原件（没有 W）⇒ 扭曲此前整段丢失。
        // 原版 clip = P·Bob·W·V·x ⇒ x = V⁻¹·W⁻¹·Bob⁻¹·P⁻¹·clip，所以 W⁻¹ 插在 rotInv 与 bobInv 之间；
        // W 不含平移 ⇒ viewInverse[3]（相机位置）不变。手部按同一个 viewInverse 落位，
        // 射线也用它 ⇒ 两者抵消，手不被扭曲（与原版一致：renderItemInHand 不吃 W）。
        nauseaWarpInv.identity();
        if (NAUSEA_WARP_ENABLED &&
                replayPose == null &&
                this.gameRenderState.optionsRenderState != null &&
                this.gameRenderState.levelRenderState.playerRenderState != null) {
            final net.minecraft.client.renderer.state.level.PlayerRenderState playerState =
                    this.gameRenderState.levelRenderState.playerRenderState;
            final float screenEffectScale =
                    this.gameRenderState.optionsRenderState.screenEffectScale;
            final float warp = Math.max(
                    playerState.portalEffectIntensity,
                    playerState.nauseaEffectIntensity) * screenEffectScale * screenEffectScale;
            if (warp > 0.0f) {
                float h = 5.0f / (warp * warp + 5.0f) - warp * 0.04f;
                h *= h;
                final float angle = playerState.spinningEffectAngle * 0.017453292f;
                // W⁻¹ = R(θ)·S(h, 1, 1)·R(−θ)
                nauseaWarpInv
                        .rotation(angle, NAUSEA_WARP_AXIS)
                        .scale(h, 1.0f, 1.0f)
                        .rotate(-angle, NAUSEA_WARP_AXIS);
            }
        }

        tempViewInv
                .translation(
                        (float) pos.x,
                        (float) pos.y,
                        (float) pos.z
                )
                .mul(rotInv)
                .mul(nauseaWarpInv)
                .mul(bobInv);

        tempViewInv.get(viewInvArray);

        viewRotationMatrix.get(viewRotArray);
        rotInv.get(handRotationArray);
        EntityRtCapture.setHandRotation(handRotationArray);

        EntityRtCapture.setHandCameraState(
                viewRotArray,
                viewInvArray,
                cameraState.pos,
                effectiveFovDegrees,
                cameraState.hudFov
        );

        tempProjInv
                .set(projectionMatrix)
                .invert();

        tempProjInv.get(projInvArray);


        if ((frameCount % 60) == 0 && RTX_DEBUG) {

            org.joml.Vector4f target =
                    new org.joml.Vector4f(
                            0.0f,
                            0.0f,
                            1.0f,
                            1.0f
                    );

            tempProjInv.transform(target);

            org.joml.Vector3f rayDir;
            if (Math.abs(target.w) > 1.0e-6f) {
                float invW = 1.0f / target.w;
                rayDir = new org.joml.Vector3f(
                        target.x * invW,
                        target.y * invW,
                        target.z * invW
                );
            } else {
                rayDir = new org.joml.Vector3f(
                        target.x,
                        target.y,
                        target.z
                );
            }

            if (rayDir.lengthSquared() > 1.0e-12f) {
                rayDir.normalize();
            } else {
                rayDir.set(0.0f, 0.0f, -1.0f);
            }

            org.joml.Vector4f worldDir =
                    new org.joml.Vector4f(
                            rayDir.x,
                            rayDir.y,
                            rayDir.z,
                            0.0f
                    );

            tempViewInv.transform(worldDir);

            System.out.println(
                    "[PRIMARY DIR]"
                            + " x=" + worldDir.x
                            + " y=" + worldDir.y
                            + " z=" + worldDir.z
                            + " length="
                            + Math.sqrt(
                            worldDir.x * worldDir.x +
                                    worldDir.y * worldDir.y +
                                    worldDir.z * worldDir.z
                    )
            );
        }

        long worldTicks = this.minecraft.level == null ? 0L : this.minecraft.level.getOverworldClockTime();
        float overworldTimePhase = Math.floorMod(worldTicks, 24000L) / 24000.0f;
        // Full at midnight on day zero. The shader adds this offset to the
        // solar angle, so a waning moon must lag (rise later each night).
        float lunarOrbitPhase = Math.floorMod(18000L - Math.floorMod(worldTicks, 192000L), 192000L)
                / 192000.0f;

        if (RTX_DEBUG && (frameCount % 64) == 0) {
            System.err.println(
                    "[RTX-TIME] phase=" + overworldTimePhase
            );
        }

        var weather = ClientWeather.advance(this.minecraft.level);
        float dimensionCode = 0.0f;
        if (this.minecraft.level != null) {
            Level level = this.minecraft.level;

            if (level.dimension().equals(Level.OVERWORLD)) {
                dimensionCode = 1.0f;
            } else if (level.dimension().equals(Level.NETHER)) {
                dimensionCode = 2.0f;
            } else if (level.dimension().equals(Level.END)) {
                dimensionCode = 3.0f;
                long tick = level.getGameTime();
                if (tick != orionEndGameTick || worldTicks != orionEndClock) {
                    orionEndClockStep = tick == orionEndGameTick + 1L
                            && worldTicks == orionEndClock + 1L;
                    orionEndGameTick = tick;
                    orionEndClock = worldTicks;
                }
                long baseTick = orionEndClockStep ? worldTicks - 1L : worldTicks;
                double fraction = orionEndClockStep
                        ? Math.clamp(this.minecraft.getDeltaTracker().getGameTimeDeltaPartialTick(false), 0.0f, 1.0f) : 0.0;
                overworldTimePhase = (float) ((Math.floorMod(baseTick, 24000L) + fraction) / 24000.0);
                lunarOrbitPhase = (float) Math.floorDiv(baseTick, 24000L);
            }
        }

        com.example.client.EndThunder.update(this.minecraft, dimensionCode == 3.0f,
                (double) lunarOrbitPhase + overworldTimePhase);
        Vec3 playerPosition = this.minecraft.player == null
                ? Vec3.ZERO : this.minecraft.player.position();
        Vec3 playerVelocity = this.minecraft.player == null
                ? Vec3.ZERO : this.minecraft.player.getDeltaMovement();
        boolean playerInWaterRaw = this.minecraft.player != null &&
                this.minecraft.player.isInWater();
        // 2026-11-16：玩家在水里走原探针（水柱顶面）；不在水里走近水探针
        //（96 格网格找水面，找不到喂哨兵）—— 供后端焦散近水门使用，详见
        // findNearbyWaterSurfaceY 的注释。
        // Invalidate both caches together. A teleport can land at the same
        // elevation, and a new world can even reuse the same XYZ.
        boolean levelChanged = waterProbeLevel.get() != this.minecraft.level;
        if (levelChanged || lastWaterProbePosition == null ||
                lastWaterProbePosition.distanceToSqr(playerPosition) >= 16.0 * 16.0) {
            if (levelChanged) {
                waterProbeLevel = new java.lang.ref.WeakReference<>(this.minecraft.level);
                java.util.Arrays.fill(swellSampleKinds, (byte) 0);
                nextSwellRefresh = 0L;
            }
            cachedNearbyWaterValid = false;
            cachedNearbyWaterFound = false;
            lastWaterSimMaskSurfaceY = Float.NaN;
            lastWaterSimMaskPlayerX = Integer.MIN_VALUE;
            lastWaterSimMaskPlayerZ = Integer.MIN_VALUE;
        }
        float waterSurfaceY =
                playerInWaterRaw
                        ? findPlayerWaterSurfaceY(playerPosition)
                        : findNearbyWaterSurfaceY(playerPosition);
        if (playerInWaterRaw) {
            lastWaterProbePosition = playerPosition;
            cachedNearbyWaterFound = waterSurfaceY > -500.0f;
            cachedNearbyWaterSurfaceY = waterSurfaceY;
            cachedNearbyWaterValid = true;
            lastNearbyWaterProbeNanos = System.nanoTime();
        }

        // 2026-11-26 (Batch V, Bug 3): Distinguish touching the water surface (1.0f) from fully
        // submerged diving (2.0f) so submerged swimming does not keep triggering surface ripples.
        boolean playerTouchesSurface = false;
        if (playerInWaterRaw && waterSurfaceY > -500.0f && this.minecraft.player != null) {
            double feetY = this.minecraft.player.getY();
            double topY = feetY + this.minecraft.player.getBbHeight();
            playerTouchesSurface =
                    (topY >= (double) waterSurfaceY - 0.12) &&
                    (feetY <= (double) waterSurfaceY + 0.25);
        }
        float playerInWater = !playerInWaterRaw
                ? 0.0f
                : (playerTouchesSurface && this.minecraft.player.getVehicle() == null ? 1.0f : 2.0f);

        // 2026-11-26 (Batch V, Bug 2): Encode sky light above water surface into [1.0, 2.0] when camera is submerged.
        boolean camInWaterBool = isRenderCameraInWater(pos);
        float underwaterSkyFactor = 1.0f;
        if (camInWaterBool && this.minecraft.level != null) {
            double probeY = waterSurfaceY > -500.0f
                    ? Math.ceil((double) waterSurfaceY)
                    : (pos.y + 1.0);
            int skyLight = this.minecraft.level.getBrightness(
                    net.minecraft.world.level.LightLayer.SKY,
                    BlockPos.containing(pos.x, probeY, pos.z));
            underwaterSkyFactor = net.minecraft.util.Mth.clamp(skyLight / 15.0f, 0.0f, 1.0f);
        }
        float cameraInWater = camInWaterBool ? (1.0f + underwaterSkyFactor) : 0.0f;

        // 2026-12-09 镜头效果状态：自动对焦距离（使用 rotInv 相机→世界矩阵）+ 环境热浪因子 + 雨镜湿度。
        updateCameraFxState(pos, this.rotInv, cameraInWater != 0.0f, overworldTimePhase);

        // 2026-11-24: update mask before updateCamera so CameraUBO receives matching origin same frame.
        updateWaterSimMask(waterSurfaceY);

        com.example.client.StormDischarge.update(this.minecraft, dimensionCode == 1.0f, weather, viewInvArray);
        NativeVulkan.updateCameraWithWeather(
                viewInvArray,
                projInvArray,
                frameCount,
                cameraNear,
                cameraFar,
                cameraFov,
                overworldTimePhase,
                lunarOrbitPhase,
                weather.total(), weather.thunder(),
                weather.total(), 0f, // All world precipitation is rendered as liquid rain.
                weather.wind(), weather.coverage(), 1f, // Cloud coverage is preblended independently of rain.
                weather.mistWeight(), weather.overcast(),
                dimensionCode,
                (float) playerPosition.x,
                (float) playerPosition.y,
                (float) playerPosition.z,
                (float) playerVelocity.x,
                (float) playerVelocity.y,
                (float) playerVelocity.z,
                playerInWater,
                waterSurfaceY,
                cameraInWater
        );

        // 2026-11-21 群系水色：玩家所在群系的 vanilla 水染色 → UBO 死车道
        // waterSimImpulse (R,G,B,valid)，着色端按海洋参照归一调制吸收/散射。
        // 每帧一次调用（getAverageWaterColor 内部做 4 角群系混合，代价低）。
        if (this.minecraft.level instanceof net.minecraft.client.multiplayer.ClientLevel tintLevel
                && this.minecraft.player != null) {
            // 本 mappings（26.x）里 BiomeColors 在 client.renderer 包，
            // getAverageWaterColor(BlockAndTintGetter, BlockPos)。
            final BlockPos playerBlockPos = BlockPos.containing(playerPosition);
            orion$sampleNether(tintLevel, BlockPos.containing(this.minecraft.gameRenderer.mainCamera().position()));
            final int tintRgb = net.minecraft.client.renderer.BiomeColors.getAverageWaterColor(
                    tintLevel,
                    playerBlockPos);
            NativeVulkan.updateWaterBiomeTint(
                    ((tintRgb >> 16) & 0xFF) / 255.0f,
                    ((tintRgb >> 8) & 0xFF) / 255.0f,
                    (tintRgb & 0xFF) / 255.0f,
                    true);
        } else {
            NativeVulkan.updateWaterBiomeTint(0.0f, 0.0f, 0.0f, false);
        }

        // 2026-11-19 rasterLod：把本引擎相机矩阵交给 EntityRtCapture（mode=14
        // 用它构造本引擎 MVP，替代 DH 自己的矩阵；DhFarFieldGeometry 从那读取）。
        // 仅拷贝两个 16 元素数组，无 Vulkan 调用。本方法是唯一权威相机入口
        //（紧接 updateCamera 之后取值，同帧一致），与 setCameraOrigin 同一模式。
        EntityRtCapture.setEngineCameraMatrices(
                viewInvArray,
                projInvArray
        );

        waterEntityWakes.tick(minecraft.level, minecraft.player, waterSurfaceY,
                waterSimMaskData, lastWaterSimMaskPlayerX, lastWaterSimMaskPlayerZ,
                WATER_SIM_MASK_EXTENT);

        frameCount++;


    }

    /**
     * 2026-12-06 镜头效果状态（rr_camera_fx.comp 的对焦 / 热浪 / 雨镜输入）。
     *
     * <p>自动对焦 = 准星射线命中距离的指数平滑（没命中 ⇒ 200 格，看天时背景全虚）。
     * 热浪因子：下界恒 1；主世界按 2 Hz 的 27 点岩浆邻域扫描（±4 格）渐入渐出。
     * 雨镜湿度跟随室外降雨。出水水膜由渲染端按相机穿越水面的时间独立控制。
     */
    private void updateCameraFxState(
            Vec3 pos,
            Matrix4fc camToWorldRot,
            boolean camInWater,
            float overworldTimePhase) {
        if (!NativeVulkan.isLoaded() || this.minecraft.level == null) {
            return;
        }

        final boolean dofOn = RTXSettingsConfig.getCamFxDof() > 0.5f;
        final boolean heatOn = RTXSettingsConfig.getCamFxHeatHaze() > 0.5f;
        final boolean wetOn = RTXSettingsConfig.getCamFxWetLens() > 0.5f;
        if (!dofOn && !heatOn && !wetOn) {
            if (!this.camFxStateZeroed) {
                this.camFxFocusSmooth = 24.0f;
                this.camFxHeatSmooth = 0.0f;
                this.camFxWetSmooth = 0.0f;
                this.camFxLavaProbe = 0.0f;
                this.camFxLastUpdateNanos = 0L;
                NativeVulkan.setCameraFxState(24.0f, 0.0f, 0.0f);
                this.camFxStateZeroed = true;
            }
            return;
        }
        this.camFxStateZeroed = false;

        final long now = System.nanoTime();
        final float dt = (this.camFxLastUpdateNanos == 0L)
                ? (1.0f / 60.0f)
                : Math.clamp((now - this.camFxLastUpdateNanos) * 1.0e-9f, 0.001f, 0.1f);
        this.camFxLastUpdateNanos = now;

        if (dofOn) {
            // 准星方向（相机空间 −Z 经 camToWorldRot 变换到世界空间）。
            final org.joml.Vector3f forward = camToWorldRot.transformDirection(
                    new org.joml.Vector3f(0.0f, 0.0f, -1.0f), new org.joml.Vector3f());

            float focusTarget = 200.0f;
            if (this.minecraft.player != null && forward.lengthSquared() > 1.0e-6f) {
                final Vec3 to = pos.add(
                        forward.x * 200.0,
                        forward.y * 200.0,
                        forward.z * 200.0);
                final net.minecraft.world.phys.BlockHitResult hit =
                        this.minecraft.level.clip(new net.minecraft.world.level.ClipContext(
                                pos,
                                to,
                                net.minecraft.world.level.ClipContext.Block.COLLIDER,
                                net.minecraft.world.level.ClipContext.Fluid.NONE,
                                this.minecraft.player));
                if (hit.getType() != net.minecraft.world.phys.HitResult.Type.MISS) {
                    focusTarget = (float) Math.max(0.6, hit.getLocation().distanceTo(pos));
                }
            }
            final float focusAlpha = 1.0f - (float) Math.exp(-dt * 6.0f);
            this.camFxFocusSmooth += (focusTarget - this.camFxFocusSmooth) * focusAlpha;
        } else {
            this.camFxFocusSmooth = 24.0f;
        }

        final Level level = this.minecraft.level;
        final BlockPos center = (heatOn || wetOn) ? BlockPos.containing(pos) : null;

        if (heatOn) {
            // 热浪：下界 / 岩浆·火焰·岩浆块邻域（4 Hz 节流）/ 酷热干旱群系正午。
            float heatTarget = 0.0f;
            if (level.dimension().equals(Level.NETHER)) {
                heatTarget = 1.0f;
            } else {
                if (now - this.camFxLavaProbeAt > 250_000_000L) {
                    this.camFxLavaProbeAt = now;
                    final BlockPos.MutableBlockPos probe = new BlockPos.MutableBlockPos();
                    float bestStrength = 0.0f;
                    for (int dy = -3; dy <= 3; ++dy) {
                        for (int dz = -6; dz <= 6; dz += 2) {
                            for (int dx = -6; dx <= 6; dx += 2) {
                                probe.set(center.getX() + dx, center.getY() + dy, center.getZ() + dz);
                                final var state = level.getBlockState(probe);
                                final boolean isHeatSource =
                                        state.getFluidState().is(FluidTags.LAVA) ||
                                        state.is(net.minecraft.world.level.block.Blocks.FIRE) ||
                                        state.is(net.minecraft.world.level.block.Blocks.SOUL_FIRE) ||
                                        state.is(net.minecraft.world.level.block.Blocks.MAGMA_BLOCK) ||
                                        state.is(net.minecraft.world.level.block.Blocks.CAMPFIRE) ||
                                        state.is(net.minecraft.world.level.block.Blocks.SOUL_CAMPFIRE);
                                if (isHeatSource) {
                                    final float dist = (float) Math.sqrt(dx * dx + dy * dy + dz * dz);
                                    final float strength = Math.clamp(1.0f - (dist - 1.5f) / 7.5f, 0.0f, 1.0f);
                                    if (strength > bestStrength) {
                                        bestStrength = strength;
                                    }
                                }
                            }
                        }
                    }
                    this.camFxLavaProbe = bestStrength;
                }
                heatTarget = this.camFxLavaProbe;
                if (level.dimension().equals(Level.OVERWORLD)
                        && ClientWeather.current().total() < 0.2f
                        && level.canSeeSky(center)) {
                    final float noonY = RTXSettingsConfig.getSunVisualSettings().preset() == RTXSettingsConfig.SolarPreset.EQUATOR
                            ? 1.0f : 0.91747714f;
                    final float sunY = noonY * (float) Math.sin(overworldTimePhase * (Math.PI * 2.0));
                    if (sunY > 0.25f) {
                        final float temp = level.getBiome(center).value().getBaseTemperature();
                        if (temp >= 1.8f) {
                            heatTarget = Math.max(heatTarget, 0.45f);
                        }
                    }
                }
            }
            final float heatAlpha = 1.0f - (float) Math.exp(-dt * 4.0f);
            this.camFxHeatSmooth += (heatTarget - this.camFxHeatSmooth) * heatAlpha;
        } else {
            this.camFxHeatSmooth = 0.0f;
            this.camFxLavaProbe = 0.0f;
        }

        if (wetOn && !camInWater) {
            float rainLevel = ClientWeather.liquid();
            // Skylight passes through glass. Use the same precipitation ceiling
            // as ParticleRtCapture at the actual camera, including third person.
            float wetTarget = rainLevel > 0.01f
                    && level.hasChunk(center.getX() >> 4, center.getZ() >> 4)
                    && center.getY() >= level.getHeight(Heightmap.Types.MOTION_BLOCKING,
                            center.getX(), center.getZ())
                    && level.canSeeSky(center)
                    ? rainLevel : 0.0f;
            final float wetAlpha = 1.0f - (float) Math.exp(-dt * 5.0f);
            this.camFxWetSmooth += (wetTarget - this.camFxWetSmooth) * wetAlpha;
        } else {
            this.camFxWetSmooth = 0.0f;
        }

        NativeVulkan.setCameraFxState(
                this.camFxFocusSmooth,
                this.camFxHeatSmooth,
                this.camFxWetSmooth);
    }

    /**
     * 2026-11-21 水体掩码上传：玩家周围 48×48 块、在 {@code waterSurfaceY}
     * 平面（向下 0.01 格取整确定探针层）逐块查流体 —— 水 = 255、陆地/未加载
     * = 0，行主序（v = z, u = x）。玩家在水里时始终跟随上传；不在水里时仅当
     * 探针结果与上次上传的水面一致（同一片水域，如岸上远眺海面）才跟随 ——
     * 探针找到别的水面时跳过，sim 侧保留上一张掩码（窗口错位时着色端按
     * UV 越界回落到无掩码旧档，不会产生垃圾数据）。
     */
    private void updateWaterSimMask(float waterSurfaceY) {
        if (this.minecraft == null ||
                !(this.minecraft.level instanceof net.minecraft.client.multiplayer.ClientLevel clientLevel) ||
                this.minecraft.player == null) {
            return;
        }
        final var player = this.minecraft.player;
        boolean regionalOnly = !Float.isFinite(waterSurfaceY) || waterSurfaceY < -500.0f ||
                (!player.isInWater() && Math.abs(player.getY() - waterSurfaceY) > 32.0);
        if (regionalOnly) waterSurfaceY = -1000.0f;

        final BlockPos playerBlock = BlockPos.containing(player.position());
        final boolean firstMask =
                lastWaterSimMaskPlayerX == Integer.MIN_VALUE ||
                lastWaterSimMaskPlayerZ == Integer.MIN_VALUE;
        final boolean moved =
                firstMask ||
                Math.abs((long) playerBlock.getX() - (long) lastWaterSimMaskPlayerX)
                        >= WATER_SIM_MASK_MOVE_MIN_BLOCKS ||
                Math.abs((long) playerBlock.getZ() - (long) lastWaterSimMaskPlayerZ)
                        >= WATER_SIM_MASK_MOVE_MIN_BLOCKS;
        final boolean surfaceChanged =
                Float.isNaN(lastWaterSimMaskSurfaceY) ||
                Math.abs(waterSurfaceY - lastWaterSimMaskSurfaceY) > 0.01f;
        final long now = System.nanoTime();
        final long elapsed = now - lastWaterSimMaskUploadNanos;
        final boolean due = elapsed >= 1_000_000_000L;
        final boolean moveIntervalReady = elapsed >= WATER_SIM_MASK_MOVE_INTERVAL_NANOS;
        if (!surfaceChanged && !due && !(moved && moveIntervalReady)) {
            return;
        }
        lastWaterSimMaskUploadNanos = now;
        lastWaterSimMaskPlayerX = playerBlock.getX();
        lastWaterSimMaskPlayerZ = playerBlock.getZ();
        lastWaterSimMaskSurfaceY = waterSurfaceY;

        final int originX = playerBlock.getX() - WATER_SIM_MASK_EXTENT / 2;
        final int originZ = playerBlock.getZ() - WATER_SIM_MASK_EXTENT / 2;
        if (regionalOnly) {
            java.util.Arrays.fill(waterSimMaskData, (byte) 0);
            uploadWaterMaskWithBiomes(clientLevel, originX, originZ);
            return;
        }
        final int probeY = (int) Math.floor(waterSurfaceY - 0.01);

        java.util.Arrays.fill(waterSimTileHasWater, false);
        boolean anyWater = false;
        com.example.client.AmbientParticles.beginFalls(clientLevel);
        for (int dz = 0; dz < WATER_SIM_MASK_EXTENT; ++dz) {
            final int rowBase = dz * WATER_SIM_MASK_EXTENT;
            final int tzBase = (dz >> 2) * WATER_SIM_MASK_TILE_COUNT;
            for (int dx = 0; dx < WATER_SIM_MASK_EXTENT; ++dx) {
                waterSimMaskCursor.set(originX + dx, probeY, originZ + dz);
                final var fluid = clientLevel.getFluidState(waterSimMaskCursor);
                final boolean isWater = fluid.is(FluidTags.WATER);
                final int offset = (rowBase + dx) * 4;
                // A=255-3*flow-depthClass. Still water keeps its existing codes.
                int wetCode = isWater ? 255 : 0;
                int localX = dx - WATER_SIM_MASK_EXTENT / 2;
                int localZ = dz - WATER_SIM_MASK_EXTENT / 2;
                if (isWater && localX * localX + localZ * localZ <= 144) {
                    var falling = net.minecraft.world.level.material.FlowingFluid.FALLING;
                    boolean vertical = fluid.hasProperty(falling) && fluid.getValue(falling);
                    int flow = 0;
                    if (!vertical && !fluid.isSource()) {
                        var v = fluid.getFlow(clientLevel, waterSimMaskCursor);
                        if (v.x*v.x + v.z*v.z > 0.001)
                            flow = 1 + ((int)Math.round(Math.atan2(v.z,v.x) * (4.0/Math.PI)) & 7);
                    }
                    waterSimMaskCursor.setY(probeY - 1);
                    var below = clientLevel.getFluidState(waterSimMaskCursor);
                    if (!below.is(FluidTags.WATER)) {
                        wetCode = 253;
                    } else {
                        waterSimMaskCursor.setY(probeY - 2);
                        if (!clientLevel.getFluidState(waterSimMaskCursor).is(FluidTags.WATER))
                            wetCode = 254;
                    }
                    if (vertical) {
                        flow = below.is(FluidTags.WATER) && below.hasProperty(falling)
                                && below.getValue(falling) ? 10 : 9;
                    } else {
                        waterSimMaskCursor.setY(probeY + 1);
                        var above = clientLevel.getFluidState(waterSimMaskCursor);
                        if (above.is(FluidTags.WATER) && above.hasProperty(falling)
                                && above.getValue(falling)) flow = 9;
                    }
                    if (flow == 9 && localX * localX + localZ * localZ <= 100)
                        com.example.client.AmbientParticles.addFall(originX + dx, probeY + 1, originZ + dz);
                    wetCode -= flow * 3;
                }
                waterSimMaskData[offset + 3] = (byte) wetCode;
                if (isWater) {
                    waterSimTileHasWater[tzBase + (dx >> 2)] = true;
                    anyWater = true;
                }
            }
        }

        // 2026-11-25 Batch N: bypass BiomeColors.getAverageWaterColor (which synchronously populates
        // 16 chunks of BlockTintCache per block moved during flight). Direct getBiome quart-grid
        // lookup on coarse 4x4 corners around water tiles + 3x3 box smooth keeps vanilla blending.
        final int fallbackRgb = clientLevel.getBiome(playerBlock).value().getWaterColor();
        final int fbR = (fallbackRgb >> 16) & 0xFF;
        final int fbG = (fallbackRgb >> 8) & 0xFF;
        final int fbB = fallbackRgb & 0xFF;

        if (!anyWater) {
            final byte rB = (byte) fbR;
            final byte gB = (byte) fbG;
            final byte bB = (byte) fbB;
            final int pixelCount = WATER_SIM_MASK_EXTENT * WATER_SIM_MASK_EXTENT;
            for (int p = 0; p < pixelCount; ++p) {
                final int offset = p * 4;
                waterSimMaskData[offset] = rB;
                waterSimMaskData[offset + 1] = gB;
                waterSimMaskData[offset + 2] = bB;
            }
            uploadWaterMaskWithBiomes(clientLevel, originX, originZ);
            return;
        }

        java.util.Arrays.fill(waterSimCornerNeeded, false);
        for (int tz = 0; tz < WATER_SIM_MASK_TILE_COUNT; ++tz) {
            for (int tx = 0; tx < WATER_SIM_MASK_TILE_COUNT; ++tx) {
                if (!waterSimTileHasWater[tz * WATER_SIM_MASK_TILE_COUNT + tx]) {
                    continue;
                }
                final int minCz = Math.max(0, tz - 1);
                final int maxCz = Math.min(WATER_SIM_MASK_COARSE_GRID - 1, tz + 2);
                final int minCx = Math.max(0, tx - 1);
                final int maxCx = Math.min(WATER_SIM_MASK_COARSE_GRID - 1, tx + 2);
                for (int cz = minCz; cz <= maxCz; ++cz) {
                    final int cRow = cz * WATER_SIM_MASK_COARSE_GRID;
                    for (int cx = minCx; cx <= maxCx; ++cx) {
                        waterSimCornerNeeded[cRow + cx] = true;
                    }
                }
            }
        }

        for (int cz = 0; cz < WATER_SIM_MASK_COARSE_GRID; ++cz) {
            final int cRow = cz * WATER_SIM_MASK_COARSE_GRID;
            final int wz = originZ + cz * WATER_SIM_MASK_COARSE_STEP;
            for (int cx = 0; cx < WATER_SIM_MASK_COARSE_GRID; ++cx) {
                final int idx = cRow + cx;
                if (waterSimCornerNeeded[idx]) {
                    waterSimMaskCursor.set(originX + cx * WATER_SIM_MASK_COARSE_STEP, probeY, wz);
                    final int rgb = clientLevel.getBiome(waterSimMaskCursor).value().getWaterColor();
                    waterSimCoarseR[idx] = (rgb >> 16) & 0xFF;
                    waterSimCoarseG[idx] = (rgb >> 8) & 0xFF;
                    waterSimCoarseB[idx] = rgb & 0xFF;
                } else {
                    waterSimCoarseR[idx] = fbR;
                    waterSimCoarseG[idx] = fbG;
                    waterSimCoarseB[idx] = fbB;
                }
            }
        }

        for (int cz = 0; cz < WATER_SIM_MASK_COARSE_GRID; ++cz) {
            final int cRow = cz * WATER_SIM_MASK_COARSE_GRID;
            for (int cx = 0; cx < WATER_SIM_MASK_COARSE_GRID; ++cx) {
                final int idx = cRow + cx;
                if (!waterSimCornerNeeded[idx]) {
                    waterSimSmoothR[idx] = fbR;
                    waterSimSmoothG[idx] = fbG;
                    waterSimSmoothB[idx] = fbB;
                    continue;
                }
                int sumR = 0;
                int sumG = 0;
                int sumB = 0;
                int count = 0;
                for (int oz = -1; oz <= 1; ++oz) {
                    final int nz = cz + oz;
                    if (nz < 0 || nz >= WATER_SIM_MASK_COARSE_GRID) {
                        continue;
                    }
                    final int nRow = nz * WATER_SIM_MASK_COARSE_GRID;
                    for (int ox = -1; ox <= 1; ++ox) {
                        final int nx = cx + ox;
                        if (nx < 0 || nx >= WATER_SIM_MASK_COARSE_GRID) {
                            continue;
                        }
                        final int nIdx = nRow + nx;
                        sumR += waterSimCoarseR[nIdx];
                        sumG += waterSimCoarseG[nIdx];
                        sumB += waterSimCoarseB[nIdx];
                        ++count;
                    }
                }
                waterSimSmoothR[idx] = (sumR + (count >> 1)) / count;
                waterSimSmoothG[idx] = (sumG + (count >> 1)) / count;
                waterSimSmoothB[idx] = (sumB + (count >> 1)) / count;
            }
        }

        final byte fbRByte = (byte) fbR;
        final byte fbGByte = (byte) fbG;
        final byte fbBByte = (byte) fbB;
        for (int dz = 0; dz < WATER_SIM_MASK_EXTENT; ++dz) {
            final int rowBase = dz * WATER_SIM_MASK_EXTENT;
            final int cz = dz >> 2;
            final int fz = dz & 3;
            final int fzInv = 4 - fz;
            final int cRow0 = cz * WATER_SIM_MASK_COARSE_GRID;
            final int cRow1 = (cz + 1) * WATER_SIM_MASK_COARSE_GRID;
            final int tRow = cz * WATER_SIM_MASK_TILE_COUNT;
            for (int dx = 0; dx < WATER_SIM_MASK_EXTENT; ++dx) {
                final int offset = (rowBase + dx) * 4;
                final int cx = dx >> 2;
                if (!waterSimTileHasWater[tRow + cx]) {
                    waterSimMaskData[offset] = fbRByte;
                    waterSimMaskData[offset + 1] = fbGByte;
                    waterSimMaskData[offset + 2] = fbBByte;
                    continue;
                }
                final int fx = dx & 3;
                final int fxInv = 4 - fx;
                final int w00 = fxInv * fzInv;
                final int w10 = fx * fzInv;
                final int w01 = fxInv * fz;
                final int w11 = fx * fz;
                final int i00 = cRow0 + cx;
                final int i10 = i00 + 1;
                final int i01 = cRow1 + cx;
                final int i11 = i01 + 1;
                waterSimMaskData[offset] = (byte) ((waterSimSmoothR[i00] * w00 + waterSimSmoothR[i10] * w10 + waterSimSmoothR[i01] * w01 + waterSimSmoothR[i11] * w11 + 8) >> 4);
                waterSimMaskData[offset + 1] = (byte) ((waterSimSmoothG[i00] * w00 + waterSimSmoothG[i10] * w10 + waterSimSmoothG[i01] * w01 + waterSimSmoothG[i11] * w11 + 8) >> 4);
                waterSimMaskData[offset + 2] = (byte) ((waterSimSmoothB[i00] * w00 + waterSimSmoothB[i10] * w10 + waterSimSmoothB[i01] * w01 + waterSimSmoothB[i11] * w11 + 8) >> 4);
                // waterShoreSky decodes these three low bits before filtering.
                // Still water: tags 11..25 cache a four-bit dry-neighbor mask.
                // The low depth class survives. Avoid extra mask taps in ray generation.
                int a = offset + 3;
                if ((waterSimMaskData[a] & 255) >= 253 && dx > 0 && dz > 0 &&
                        dx + 1 < WATER_SIM_MASK_EXTENT && dz + 1 < WATER_SIM_MASK_EXTENT) {
                    int stride = 4 * WATER_SIM_MASK_EXTENT;
                    int bank = (waterSimMaskData[a-4] == 0 ? 1 : 0)
                            | (waterSimMaskData[a+4] == 0 ? 2 : 0)
                            | (waterSimMaskData[a-stride] == 0 ? 4 : 0)
                            | (waterSimMaskData[a+stride] == 0 ? 8 : 0);
                    if (bank != 0) waterSimMaskData[a] -= (byte)(3 * (10 + bank));
                }
                int localX = dx - WATER_SIM_MASK_EXTENT / 2;
                int localZ = dz - WATER_SIM_MASK_EXTENT / 2;
                if (waterSimMaskData[offset + 3] != 0 && localX * localX + localZ * localZ <= 144) {
                    waterSimMaskCursor.set(originX + dx, probeY + 1, originZ + dz);
                    int sky = clientLevel.getBrightness(net.minecraft.world.level.LightLayer.SKY, waterSimMaskCursor);
                    int code = (sky * 7 + 7) / 15;
                    waterSimMaskData[offset] = (byte) ((waterSimMaskData[offset] & 254) | (code >> 2));
                    waterSimMaskData[offset + 1] = (byte) ((waterSimMaskData[offset + 1] & 254) | ((code >> 1) & 1));
                    waterSimMaskData[offset + 2] = (byte) ((waterSimMaskData[offset + 2] & 254) | (code & 1));
                }
            }
        }
        uploadWaterMaskWithBiomes(clientLevel, originX, originZ);
    }

    private void uploadWaterMaskWithBiomes(net.minecraft.client.multiplayer.ClientLevel clientLevel,
                                           int originX, int originZ) {
        // Cover 384x384 blocks independently of the local surface probe.
        // Bit 1 in R/B carries biome type. Alpha and the skylight LSBs survive.
        final int size = WATER_SIM_MASK_EXTENT;
        final int gridX = Math.floorDiv(originX + size / 2, 8) - size / 2;
        final int gridZ = Math.floorDiv(originZ + size / 2, 8) - size / 2;
        final int sampleY = clientLevel.getSeaLevel() - 1;
        final long now = System.nanoTime();
        boolean refresh = nextSwellRefresh == 0L || now - nextSwellRefresh >= 0;
        if (refresh) nextSwellRefresh = now + 1_000_000_000L;
        for (int z = 0; z < size; z++) {
            int gz = gridZ + z;
            int row = Math.floorMod(gz, size) * size;
            for (int x = 0; x < size; x++) {
                int gx = gridX + x;
                int slot = row + Math.floorMod(gx, size);
                long key = ((long) gx << 32) | (gz & 0xffffffffL);
                boolean same = swellSampleKeys[slot] == key;
                int type = same ? swellSampleKinds[slot] : 0;
                if (refresh || !same) {
                    int wx = gx * 8, wz = gz * 8;
                    if (clientLevel.hasChunk(wx >> 4, wz >> 4)) {
                        var biome = clientLevel.getBiome(waterSimMaskCursor.set(wx, sampleY, wz));
                        type = biome.is(net.minecraft.tags.BiomeTags.IS_OCEAN) ? 3
                                : biome.is(net.minecraft.tags.BiomeTags.IS_RIVER) ? 1 : 2;
                    }
                    swellSampleKinds[slot] = (byte) type;
                    swellSampleKeys[slot] = key;
                }
                int index = (z * size + x) * 4;
                waterSimMaskData[index] = (byte) ((waterSimMaskData[index] & 253) | (type & 2));
                waterSimMaskData[index+2] = (byte) ((waterSimMaskData[index+2] & 253) | ((type & 1) << 1));
            }
        }
        NativeVulkan.updateWaterSimMask(
                waterSimMaskData,
                WATER_SIM_MASK_EXTENT,
                originX,
                originZ
        );
    }
}
