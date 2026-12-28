// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.mixin;

import net.minecraft.client.renderer.texture.Stitcher;
import org.spongepowered.asm.mixin.Final;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.Mutable;
import org.spongepowered.asm.mixin.Shadow;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * MC 26.2 Stitcher adds (1 << mipLevel) << clamp(anisoBit - 1, 0, 4) padding per sprite
 * for vanilla hardware anisotropic filtering. On 128x+ resource packs this bloats
 * 128x128 blocks to 192x192 (4x VRAM: 8K -> 16K) and 512x512 entity sheets to 516x516
 * (4x VRAM: 4K -> 8K). Orion RT uses sprite-aligned mip chains with anisotropy off, so
 * zeroing Stitcher padding keeps 100% original sprite resolution while saving ~1.5-2.0 GB VRAM.
 */
@Mixin(Stitcher.class)
public class StitcherMixin {

    private static final boolean STITCHER_ZERO_PADDING_OPT = true;

    @Shadow
    @Final
    @Mutable
    private int padding;

    @Inject(method = "<init>", at = @At("TAIL"))
    private void onInitZeroPadding(int maxWidth, int maxHeight, int mipLevel, int anisoBit, CallbackInfo ci) {
        if (STITCHER_ZERO_PADDING_OPT && this.padding > 0) {
            this.padding = 0;
        }
    }
}
