// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.mixin.neoforge;

import com.example.client.BlockModelLighterHooks;
import com.mojang.blaze3d.vertex.QuadInstance;
import net.minecraft.client.renderer.block.BlockAndTintGetter;
import net.minecraft.client.resources.model.geometry.BakedQuad;
import net.minecraft.core.BlockPos;
import net.minecraft.world.level.block.state.BlockState;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * NeoForge replaces {@code BlockModelLighter} with {@code EnhancedBlockModelLighter},
 * which overrides both prepare methods without always calling {@code super}.
 */
@Mixin(targets = "net.neoforged.neoforge.client.model.ao.EnhancedBlockModelLighter", remap = false)
public class NeoForgeEnhancedLighterMixin {

    @Inject(
            method = "prepareQuadAmbientOcclusion",
            at = @At("RETURN"),
            remap = false
    )
    private void orion$tagGlassAO(
            BlockAndTintGetter level,
            BlockState state,
            BlockPos pos,
            BakedQuad quad,
            QuadInstance outputInstance,
            CallbackInfo ci
    ) {
        BlockModelLighterHooks.postPrepareQuad(state, pos, outputInstance);
    }

    @Inject(
            method = "prepareQuadFlat",
            at = @At("RETURN"),
            remap = false
    )
    private void orion$tagGlassFlat(
            BlockAndTintGetter level,
            BlockState state,
            BlockPos pos,
            int lightCoords,
            BakedQuad quad,
            QuadInstance outputInstance,
            CallbackInfo ci
    ) {
        BlockModelLighterHooks.postPrepareQuad(state, pos, outputInstance);
    }
}
