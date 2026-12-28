// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.mixin;

import com.example.client.VanillaViewEffects;
import net.minecraft.client.renderer.LightmapRenderStateExtractor;
import net.minecraft.client.renderer.state.LightmapRenderState;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * 2026-12-06 原版视觉效果：把原版光照图的夜视 / 黑暗脉动 / Boss 压暗转给 RT 后端。
 *
 * <p>{@code extract} 在 {@code needsUpdate == false} 时提前返回，但 state 是常驻对象、
 * 字段保留上一次的值 ⇒ 在 RETURN 读到的始终是原版当前生效的值。
 */
@Mixin(LightmapRenderStateExtractor.class)
public class LightmapViewFxMixin {

    @Inject(method = "extract", at = @At("RETURN"))
    private void rtx$forwardLightEffects(
            LightmapRenderState state,
            float partialTick,
            CallbackInfo ci) {
        VanillaViewEffects.onLightmapExtract(state);
    }
}
