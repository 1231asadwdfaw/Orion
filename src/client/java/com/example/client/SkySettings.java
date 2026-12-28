// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client;

import com.example.client.config.RTXSettingsConfig;
import com.example.client.config.RTXSettingsConfig.*;
import com.example.client.config.SkyPreset;
import com.example.vulkan.NativeVulkan;

/** Apply the cloud controls captured on 2026-12-24. Never import an entire user config. */
final class SkySettings {
    private SkySettings() {}

    static CloudSettings cloudFromPreset(SkyPreset p, CloudSettings base) {
        return new CloudSettings(p.enabled(), p.bottom(), p.thickness(), p.coverage(),
                p.density(), base.detailStrength(), base.quality(), p.size(), base.distribution(),
                base.baseFeather(), base.sunlightStrength());
    }

    static CirrusSettings cirrusFromPreset(SkyPreset p) {
        return new CirrusSettings(p.cirrus(), p.altitude(), p.bias(), p.cirrusDensity(),
                p.scale(), p.stretch(), p.speed(), p.brightness());
    }

    /** 用户显式点选预设：只落盘 SkyPreset 拥有的字段，不再覆写 detail/style/aerial/type/silver 等用户自有设置。 */
    static void apply(SkyPreset p) {
        var oldClouds = RTXSettingsConfig.getCloudSettings();
        var oldShape = RTXSettingsConfig.getCloudShape2Settings();
        var oldLight = RTXSettingsConfig.getCloudLight2Settings();
        var clouds = cloudFromPreset(p, oldClouds);
        var cirrus = cirrusFromPreset(p);
        var shape = new CloudShape2Settings(oldShape.detailScale(), p.contrast(), p.profile());
        var light = new CloudLight2Settings(oldLight.powderEffect(), oldLight.silverSpread(),
                p.sharpness(), p.baseErosion());
        float randomMin = RTXSettingsConfig.getCloudDensityRandomMin();

        RTXSettingsConfig.setCloudSettings(clouds);
        RTXSettingsConfig.setCirrusSettings(cirrus);
        RTXSettingsConfig.setCloudShape2Settings(shape);
        RTXSettingsConfig.setCloudLight2Settings(light);
        RTXSettingsConfig.setCloudDensityRandomEnabled(p.randomDensity());
        RTXSettingsConfig.setCloudWeatherScale(p.weatherScale());
        RTXSettingsConfig.setCloudErosionScale(p.erosionScale());
        RTXSettingsConfig.setCloudViewDistance(p.viewDistance());
        RTXSettingsConfig.setCloudClusterBreakup(p.breakup());
        RTXSettingsConfig.setCloudCurvature(p.curvature());

        if (!NativeVulkan.isLoaded()) return;
        // Push back what Config actually stored (setters may round), so native == saved JSON.
        var storedClouds = RTXSettingsConfig.getCloudSettings();
        var storedCirrus = RTXSettingsConfig.getCirrusSettings();
        var storedShape = RTXSettingsConfig.getCloudShape2Settings();
        var storedLight = RTXSettingsConfig.getCloudLight2Settings();
        boolean ok = pushClouds(storedClouds);
        ok &= NativeVulkan.applyCirrusSettings(storedCirrus);
        ok &= NativeVulkan.setCloudShape2Params(storedShape.toParamArray());
        ok &= NativeVulkan.setCloudLight2Params(storedLight.toParamArray());
        ok &= NativeVulkan.setCloudDensityRandom(p.randomDensity(), randomMin);
        ok &= NativeVulkan.setCloudWeatherScale(p.weatherScale());
        ok &= NativeVulkan.setCloudErosionScale(p.erosionScale());
        ok &= NativeVulkan.setCloudViewDistance(p.viewDistance());
        ok &= NativeVulkan.setCloudClusterBreakup(p.breakup());
        ok &= NativeVulkan.setCloudCurvature(p.curvature());
        if (!ok) System.err.println("[RTX WEATHER] Rejected cloud settings for " + p.name());
    }

    /**
     * 自动随机天气轮换的原生预览：只推送给 native 画面，绝不写 RTXSettingsConfig、
     * 不标 settingsDirty，因此后台天气切换永远不会污染或覆盖用户保存的云设置。
     */
    static void applyPreview(SkyPreset p, CloudSettings clouds, CirrusSettings cirrus) {
        if (!NativeVulkan.isLoaded()) return;
        var oldShape = RTXSettingsConfig.getCloudShape2Settings();
        var oldLight = RTXSettingsConfig.getCloudLight2Settings();
        float randomMin = RTXSettingsConfig.getCloudDensityRandomMin();
        var shape = new CloudShape2Settings(oldShape.detailScale(), p.contrast(), p.profile());
        var light = new CloudLight2Settings(oldLight.powderEffect(), oldLight.silverSpread(),
                p.sharpness(), p.baseErosion());

        boolean ok = pushClouds(clouds);
        ok &= NativeVulkan.applyCirrusSettings(cirrus);
        ok &= NativeVulkan.setCloudShape2Params(shape.toParamArray());
        ok &= NativeVulkan.setCloudLight2Params(light.toParamArray());
        ok &= NativeVulkan.setCloudDensityRandom(p.randomDensity(), randomMin);
        ok &= NativeVulkan.setCloudWeatherScale(p.weatherScale());
        ok &= NativeVulkan.setCloudErosionScale(p.erosionScale());
        ok &= NativeVulkan.setCloudViewDistance(p.viewDistance());
        ok &= NativeVulkan.setCloudClusterBreakup(p.breakup());
        ok &= NativeVulkan.setCloudCurvature(p.curvature());
        if (!ok) System.err.println("[RTX WEATHER] Rejected preview cloud settings for " + p.name());
    }

    static boolean pushClouds(CloudSettings c) {
        return NativeVulkan.setCloudSettings(c.enabled(), c.bottom(), c.thickness(), c.coverage(),
                c.density(), c.detailStrength(), c.quality(), c.size(), c.distribution(),
                c.baseFeather(), c.sunlightStrength());
    }
}
