// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.mixin;

import com.example.client.VanillaViewEffects;
import net.minecraft.client.Camera;
import net.minecraft.client.DeltaTracker;
import net.minecraft.client.multiplayer.ClientLevel;
import net.minecraft.client.renderer.fog.FogData;
import net.minecraft.client.renderer.fog.FogRenderer;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfoReturnable;

/**
 * 2026-12-06 原版视觉效果：把原版本帧算好的环境雾（岩浆 / 细雪 / 失明 / 黑暗）
 * 转给 RT 后端。原版光栅仍照常拿这份 FogData，本 mixin 只读不改。
 */
@Mixin(FogRenderer.class)
public class FogRendererViewFxMixin {

    @Inject(method = "setupFog", at = @At("RETURN"))
    private void rtx$forwardViewFog(
            Camera camera,
            int renderDistance,
            DeltaTracker deltaTracker,
            float darkenWorldAmount,
            ClientLevel level,
            CallbackInfoReturnable<FogData> cir) {
        VanillaViewEffects.onFogSetup(camera, cir.getReturnValue());
    }
}
