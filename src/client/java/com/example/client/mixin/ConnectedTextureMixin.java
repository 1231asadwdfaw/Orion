// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.mixin;

import com.example.client.ctm.ConnectedTextures;
import net.minecraft.client.renderer.block.BlockAndTintGetter;
import net.minecraft.client.renderer.block.BlockQuadOutput;
import net.minecraft.client.renderer.block.ModelBlockRenderer;
import net.minecraft.client.resources.model.geometry.BakedQuad;
import net.minecraft.core.BlockPos;
import net.minecraft.world.level.block.state.BlockState;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.ModifyVariable;

@Mixin(ModelBlockRenderer.class)
public class ConnectedTextureMixin {
    @ModifyVariable(method = "putQuadWithTint", at = @At("HEAD"), argsOnly = true, ordinal = 0)
    private BakedQuad orion$connect(BakedQuad quad, BlockQuadOutput output, float x, float y, float z,
                                   BlockAndTintGetter level, BlockState state, BlockPos pos, BakedQuad original) {
        return ConnectedTextures.resolve(quad, level, state, pos);
    }
}
