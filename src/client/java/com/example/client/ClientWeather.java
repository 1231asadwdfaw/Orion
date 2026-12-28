// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client;

import com.example.client.config.RTXSettingsConfig;
import com.example.client.config.RTXSettingsConfig.CirrusSettings;
import com.example.client.config.RTXSettingsConfig.CloudSettings;
import com.example.client.config.SkyPreset;
import com.example.vulkan.NativeVulkan;
import java.lang.ref.WeakReference;
import java.util.Random;
import net.minecraft.client.Minecraft;
import net.minecraft.client.multiplayer.ClientLevel;
import net.minecraft.core.BlockPos;
import net.minecraft.world.level.Level;
import net.minecraft.world.level.biome.Biome;

/** Updated by GameRenderer before camera effects, native rendering and particle capture. */
public final class ClientWeather {
    private static WeakReference<ClientLevel> previous = new WeakReference<>(null);
    private static final SkyCycle cycle = new SkyCycle(new Random());
    private static long lastTick, lastFrame;
    private static WeatherFrame current = WeatherFrame.DRY;
    private static boolean temporaryClouds;
    private static float progress = 1, startCoverage;
    private static CirrusSettings fromCirrus, shownCirrus;
    private static CloudSettings fadingOut;
    private static float startOvercast, overcast, startMist, mist;
    // Target display layers for in-flight fades. previewActive=true means the native weather
    // layer is an auto-scheduler preview and must not be persisted into the user's JSON config.
    private static CloudSettings targetClouds = RTXSettingsConfig.getCloudSettings();
    private static CirrusSettings targetCirrus = RTXSettingsConfig.getCirrusSettings();
    private static boolean previewActive;
    private static long lastPeriodicFlushNanos;

    private ClientWeather() {}

    public static String activeName() {
        return cycle.active() == 0 ? "" : SkyPreset.get(cycle.active()).name();
    }

    public static void select(int mode) {
        RTXSettingsConfig.setSkyWeatherPreset(mode);
        updateSelection(0, mode != 0);
        RTXSettingsConfig.flush();
    }

    /** Manual cloud edits in the settings screen supersede any running native-only weather preview. */
    public static void onManualCloudConfigApplied() {
        previewActive = false;
        targetClouds = RTXSettingsConfig.getCloudSettings();
        targetCirrus = RTXSettingsConfig.getCirrusSettings();
        fromCirrus = targetCirrus;
        shownCirrus = targetCirrus;
    }

    private static void updateSelection(long ticks) {
        // 固定预设（skyWeatherPreset 1..13）在进世界和后台 tick 不覆盖用户已保存的云层/卷云参数：
        // native 启动时已从 Config 恢复了用户云设置，进世界直接生效（不再出现“进去没云、开设置才出云”）。
        // 只有用户在界面里显式点选预设（select()）才落盘应用该预设；自动随机（0）才在后台做原生预览轮换。
        int requested = RTXSettingsConfig.getSkyWeatherPreset();
        if (requested != 0) {
            cycle.advance(requested, RTXSettingsConfig.getSkyWeatherMinutes(), ticks);
            previewActive = false;
            return;
        }
        updateSelection(ticks, false);
    }

    private static void updateSelection(long ticks, boolean persist) {
        int previousId = cycle.active();
        int next = cycle.advance(RTXSettingsConfig.getSkyWeatherPreset(),
                RTXSettingsConfig.getSkyWeatherMinutes(), ticks);
        if (next == previousId) return;

        var old = previewActive ? targetClouds : RTXSettingsConfig.getCloudSettings();
        var oldCirrus = previewActive ? targetCirrus : RTXSettingsConfig.getCirrusSettings();
        fromCirrus = progress < 1 && shownCirrus != null ? shownCirrus : oldCirrus;
        startCoverage = progress < 1 ? current.coverage() : old.coverage();
        var target = SkyPreset.get(next);
        startOvercast = overcast;
        startMist = mist;
        progress = previousId == 0 ? 1 : 0;
        // Hold the outgoing layer until the coverage ramp reaches zero.
        if (!old.enabled() && !fromCirrus.enabled() && target.enabled() && fadingOut == null) startCoverage = 0;
        if (progress < 1 && !target.enabled() && !target.cirrus() && startCoverage > 0) {
            if (old.enabled()) fadingOut = old;
        } else {
            fadingOut = null;
        }
        temporaryClouds = false;
        if (persist) {
            SkySettings.apply(target);
            targetClouds = RTXSettingsConfig.getCloudSettings();
            targetCirrus = RTXSettingsConfig.getCirrusSettings();
            previewActive = false;
        } else {
            targetClouds = SkySettings.cloudFromPreset(target, RTXSettingsConfig.getCloudSettings());
            targetCirrus = SkySettings.cirrusFromPreset(target);
            previewActive = true;
            SkySettings.applyPreview(target, targetClouds, targetCirrus);
        }
        if (fadingOut != null && NativeVulkan.isLoaded()) SkySettings.pushClouds(fadingOut);
    }

    public static WeatherFrame advance(ClientLevel level) {
        long now = System.nanoTime();
        // 周期性脏落盘兜底：任何模块 markDirty() 后最多 2s 落盘，不再依赖用户开关设置界面。
        if (now - lastPeriodicFlushNanos >= 2_000_000_000L) {
            lastPeriodicFlushNanos = now;
            RTXSettingsConfig.flush();
        }
        float dt = Math.clamp((now - lastFrame) * 1e-9f, 0f, .25f);
        lastFrame = now;

        if (level == null || !level.dimension().equals(Level.OVERWORLD)) {
            previous.clear();
            return current = WeatherFrame.DRY;
        }
        long tick = level.getGameTime();
        boolean sameLevel = level == previous.get();
        if (!sameLevel) previous = new WeakReference<>(level);
        // 自动随机预览跨维度/重进世界后补推一次原生预览，确保 native 画面与 previewActive 状态一致。
        if (!sameLevel && previewActive && cycle.active() >= 1 && cycle.active() <= SkyPreset.count()) {
            SkySettings.applyPreview(SkyPreset.get(cycle.active()), targetClouds, targetCirrus);
        }
        // Keep an open editor's pending values stable, including in multiplayer.
        if (Minecraft.getInstance().gui.screen() == null) {
            updateSelection(sameLevel ? tick - lastTick : 0);
        }
        lastTick = tick;

        var clouds = previewActive ? targetClouds : RTXSettingsConfig.getCloudSettings();
        // Cirrus samples cloudParams0.z even with the volumetric layer disabled.
        float coverage = clouds.coverage();
        float targetOvercast = SkyPreset.isOvercast(cycle.active()) ? 1 : 0;
        float targetMist = cycle.active() == 10 ? 1 : 0; // Only the second overcast preset.
        overcast = targetOvercast;
        mist = targetMist;
        if (progress < 1) {
            progress = Math.min(1, progress + dt / RTXSettingsConfig.getUdwTransitionSeconds());
            float t = progress * progress * (3 - 2 * progress);
            overcast = mix(startOvercast, targetOvercast, t);
            mist = mix(startMist, targetMist, t);
            float endCoverage = fadingOut == null ? coverage : 0;
            if (progress < 1) coverage = mix(startCoverage, endCoverage, t);
            var target = previewActive ? targetCirrus : RTXSettingsConfig.getCirrusSettings();
            shownCirrus = blendCirrus(fromCirrus, target, t);
            if (NativeVulkan.isLoaded()) {
                NativeVulkan.applyCirrusSettings(shownCirrus);
                if (progress == 1 && fadingOut != null) SkySettings.pushClouds(clouds);
            }
            if (progress == 1) fadingOut = null;
        }
        current = WeatherFrame.fromWorld(level.getRainLevel(1f), level.getThunderLevel(1f),
                RTXSettingsConfig.getWindSettings().strength(), coverage, mist, overcast);

        // World rain can arrive during a clear or cirrus-only preset.
        boolean needClouds = !clouds.enabled() && fadingOut == null && current.total() > .01f;
        if (temporaryClouds != needClouds && NativeVulkan.isLoaded()) {
            var layer = needClouds ? new CloudSettings(true, 1300, 2600, coverage, 2.8f,
                    clouds.detailStrength(), clouds.quality(), .15f, clouds.distribution(),
                    clouds.baseFeather(), clouds.sunlightStrength()) : clouds;
            if (SkySettings.pushClouds(layer)) temporaryClouds = needClouds;
        }
        return current;
    }

    private static CirrusSettings blendCirrus(CirrusSettings a, CirrusSettings b, float t) {
        if (t >= 1 || (!a.enabled() && !b.enabled())) return b;
        var x = a.enabled() ? a : b;
        var y = b.enabled() ? b : a;
        return new CirrusSettings(true, mix(x.altitude(), y.altitude(), t),
                mix(x.coverageBias(), y.coverageBias(), t),
                mix(a.enabled() ? a.density() : 0, b.enabled() ? b.density() : 0, t),
                mix(x.scale(), y.scale(), t), mix(x.stretch(), y.stretch(), t),
                mix(x.speed(), y.speed(), t), mix(x.brightness(), y.brightness(), t));
    }

    private static float mix(float a, float b, float t) { return a + (b - a) * t; }

    public static WeatherFrame current() { return current; }
    public static float liquid() { return current.total(); }

    // Server weather packets carry world intensity, not the cause of the rain.
    // Keep roof occlusion in both particle paths but do not veto rain by biome.
    static Biome.Precipitation precipitationAt(ClientLevel level, BlockPos pos) {
        return current.total() > 0 && level.hasChunkAt(pos)
                ? Biome.Precipitation.RAIN : Biome.Precipitation.NONE;
    }
}
