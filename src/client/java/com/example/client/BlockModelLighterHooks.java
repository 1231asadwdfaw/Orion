// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client;

import com.mojang.blaze3d.vertex.QuadInstance;
import net.minecraft.core.BlockPos;
import net.minecraft.world.item.DyeColor;
import net.minecraft.world.level.block.Block;
import net.minecraft.world.level.block.Blocks;
import net.minecraft.world.level.block.StainedGlassBlock;
import net.minecraft.world.level.block.state.BlockState;

import java.util.IdentityHashMap;

/**
 * Shared post-prepare hook invoked by both Fabric's {@code BlockModelLighterMixin}
 * and NeoForge's {@code NeoForgeEnhancedLighterMixin}.
 */
public final class BlockModelLighterHooks {

    private static final boolean RTX_DEBUG =
            Boolean.getBoolean("rtx.debug");

    private static final boolean STRIP_VANILLA_RASTER_SHADE = true;

    /**
     * 门探针开关：{@code -Dorion.doorProbe=1}。
     */
    private static final boolean DOOR_PROBE =
            Boolean.getBoolean("orion.doorProbe")
                    || "1".equals(System.getProperty("orion.doorProbe"));

    private static long doorProbeLastNs;

    private static final IdentityHashMap<Block, Integer> STAINED_PANE_MARKERS =
            createStainedPaneMarkers();

    private BlockModelLighterHooks() {
    }

    private static IdentityHashMap<Block, Integer> createStainedPaneMarkers() {
        IdentityHashMap<Block, Integer> markers = new IdentityHashMap<>(32);
        for (DyeColor dye : DyeColor.values()) {
            markers.put(Blocks.STAINED_GLASS_PANE.pick(dye), 3 + dye.getId());
        }
        return markers;
    }

    private static void probeDoor(
            final BlockState state,
            final BlockPos pos,
            final QuadInstance outputInstance
    ) {
        if (!DOOR_PROBE
                || !(state.getBlock() instanceof net.minecraft.world.level.block.DoorBlock)) {
            return;
        }
        final long now = System.nanoTime();
        if (now - doorProbeLastNs < 1_000_000_000L) {
            return;
        }
        final var player = net.minecraft.client.Minecraft.getInstance().player;
        if (player == null
                || player.distanceToSqr(pos.getX() + 0.5, pos.getY() + 0.5, pos.getZ() + 0.5) > 36.0) {
            return;
        }
        doorProbeLastNs = now;
        final StringBuilder line = new StringBuilder("[RTX-DOOR] pos=").append(pos)
                .append(" half=").append(state.getValue(net.minecraft.world.level.block.DoorBlock.HALF))
                .append(" facing=").append(state.getValue(net.minecraft.world.level.block.DoorBlock.FACING));
        for (int vertex = 0; vertex < 4; ++vertex) {
            final int light = outputInstance.getLightCoords(vertex);
            line.append(" v").append(vertex)
                    .append("(sky=").append(light >> 16 & 0xFFFF)
                    .append(",block=").append(light & 0xFFFF)
                    .append(",color=").append(Integer.toHexString(outputInstance.getColor(vertex)))
                    .append(')');
        }
        System.out.println(line);
    }

    private static int glassMarker(BlockState state) {
        var block = state.getBlock();

        if (block == Blocks.GLASS || block == Blocks.GLASS_PANE) {
            return 2;
        }

        if (block instanceof StainedGlassBlock stainedGlass) {
            final int dyeId = Math.max(0, Math.min(15, stainedGlass.getColor().getId()));
            return 3 + dyeId;
        }

        final Integer paneMarker = STAINED_PANE_MARKERS.get(block);
        if (paneMarker != null) {
            return paneMarker;
        }

        return 0;
    }

    private static void tagGlass(BlockState state, QuadInstance outputInstance) {
        final int marker = glassMarker(state);
        if (marker == 0) {
            return;
        }

        if (RTX_DEBUG) {
            System.out.println(
                    "[T1-1B GLASS PROBE]"
                            + " block="
                            + state.getBlock()
                            + " marker="
                            + marker
            );
        }

        for (int vertex = 0; vertex < 4; ++vertex) {
            int lightCoords = outputInstance.getLightCoords(vertex);
            outputInstance.setLightCoords(
                    vertex,
                    (lightCoords & 0x00FFFFFF) | (marker << 24)
            );
        }
    }

    public static void postPrepareQuad(
            BlockState state,
            BlockPos pos,
            QuadInstance outputInstance
    ) {
        probeDoor(state, pos, outputInstance);
        if (STRIP_VANILLA_RASTER_SHADE) {
            outputInstance.setColor(-1);
        }
        tagGlass(state, outputInstance);
    }
}
