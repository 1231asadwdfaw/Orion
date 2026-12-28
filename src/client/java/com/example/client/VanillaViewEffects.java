// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client;

import com.example.vulkan.NativeVulkan;
import net.minecraft.client.Camera;
import net.minecraft.client.renderer.fog.FogData;
import net.minecraft.client.renderer.state.LightmapRenderState;
import net.minecraft.world.effect.MobEffects;
import net.minecraft.world.entity.Entity;
import net.minecraft.world.entity.LivingEntity;
import net.minecraft.world.level.material.FogType;

/**
 * 2026-12-06 原版视觉效果转发。
 *
 * <p>RT 整帧不走原版 lightmap 与 fog，于是这些原版玩法效果在 RT 画面里全部失效：
 * 夜视（含潮涌能量水下视野）、失明、黑暗（监守者）、镜头在岩浆 / 细雪里的近雾、
 * Boss 战压暗。这里不重算任何原版逻辑，只把原版自己算好的产物原样交给后端：
 * <ul>
 *   <li>{@link #onFogSetup}：{@code FogRenderer.setupFog} 的返回值（起止距离 + 颜色）；
 *       环境判定照抄 {@code FogRenderer.FOG_ENVIRONMENTS} 的顺序
 *       （岩浆 → 细雪 → 失明 → 黑暗 → 水 → 大气），水与大气雾 RT 自己有，不转发。</li>
 *   <li>{@link #onLightmapExtract}：{@code LightmapRenderState} 的三个效果量。</li>
 * </ul>
 */
public final class VanillaViewEffects {

    public static final int FOG_NONE = 0;
    public static final int FOG_LAVA = 1;
    public static final int FOG_POWDER_SNOW = 2;
    public static final int FOG_MOB_EFFECT = 3;

    private VanillaViewEffects() {
    }

    public static void onFogSetup(Camera camera, FogData fog) {
        if (!NativeVulkan.isLoaded() || camera == null || fog == null) {
            return;
        }

        final int mode = classify(camera);
        if (mode == FOG_NONE || fog.color == null) {
            NativeVulkan.setVanillaViewFog(FOG_NONE, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f);
            return;
        }

        NativeVulkan.setVanillaViewFog(
                mode,
                fog.environmentalStart,
                fog.environmentalEnd,
                fog.color.x,
                fog.color.y,
                fog.color.z,
                fog.color.w);
    }

    public static void onLightmapExtract(LightmapRenderState state) {
        if (!NativeVulkan.isLoaded() || state == null) {
            return;
        }
        NativeVulkan.setVanillaLightEffects(
                state.nightVisionEffectIntensity,
                state.darknessEffectScale,
                state.bossOverlayWorldDarkening);
    }

    private static int classify(Camera camera) {
        final FogType fluid = camera.getFluidInCamera();
        if (fluid == FogType.LAVA) {
            return FOG_LAVA;
        }
        if (fluid == FogType.POWDER_SNOW) {
            return FOG_POWDER_SNOW;
        }
        final Entity entity = camera.entity();
        if (entity instanceof LivingEntity living
                && (living.hasEffect(MobEffects.BLINDNESS)
                || living.hasEffect(MobEffects.DARKNESS))) {
            return FOG_MOB_EFFECT;
        }
        return FOG_NONE;
    }
}
