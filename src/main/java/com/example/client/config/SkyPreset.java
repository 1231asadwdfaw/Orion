// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.config;

/** Snapshot order is the persisted ID (one-based). Append new entries, never reorder.
 * The first ten captures predate cirrus. Keep that layer off for those skies.
 */
public record SkyPreset(String name, boolean enabled, float bottom, float thickness,
        float coverage, float density, float size,
        float viewDistance, float weatherScale, float breakup, float curvature, boolean randomDensity,
        float erosionScale, float contrast, float profile, float sharpness, float baseErosion,
        boolean cirrus, float altitude, float bias, float cirrusDensity, float scale,
        float stretch, float speed, float brightness) {
    private static final SkyPreset[] ALL = {
        new SkyPreset("多云", true, 2000.0f, 2304.0f, 0.55f, 3.0f, 0.15f,
                60000.0f, 0.6f, 1.5f, 5.25f, true, 1.5f, 1.0f, 2.0f, 0.45000002f, 1.25f,
                false, 9500f, 0f, 1f, 1f, 1f, 1f, 1f),
        new SkyPreset("多云2", true, 2000.0f, 2304.0f, 0.55f, 3.0f, 0.15f,
                60000.0f, 0.6f, 0.0f, 5.25f, false, 1.5f, 1.0f, 2.0f, 0.45000002f, 1.25f,
                false, 9500f, 0f, 1f, 1f, 1f, 1f, 1f),
        new SkyPreset("鱼鳞云", true, 8000.0f, 2304.0f, 0.52f, 3.35f, 0.5f,
                60000.0f, 0.55f, 0.0f, 5.25f, true, 1.5f, 1.0f, 2.0f, 0.45f, 1.25f,
                false, 9500f, 0f, 1f, 1f, 1f, 1f, 1f),
        new SkyPreset("棉絮云", true, 4900.0f, 1750.0f, 0.52f, 3.35f, 0.1375f,
                60000.0f, 0.6f, 0.0f, 5.25f, true, 1.5f, 0.95f, 2.0f, 0.45f, 0.55f,
                false, 9500f, 0f, 1f, 1f, 1f, 1f, 1f),
        new SkyPreset("晴间多云", true, 800.0f, 2250.0f, 0.6f, 7.9f, 0.1375f,
                12000.0f, 0.6f, 1.5f, 10.0f, false, 0.2f, 0.5f, 0.5f, 1.5f, 0.5f,
                false, 9500f, 0f, 1f, 1f, 1f, 1f, 1f),
        new SkyPreset("晴朗多云2", true, 800.0f, 2250.0f, 0.5f, 7.35f, 0.1375f,
                60000.0f, 0.6f, 0.0f, 10.0f, false, 0.2f, 0.5f, 0.5f, 1.5f, 0.5f,
                false, 9500f, 0f, 1f, 1f, 1f, 1f, 1f),
        new SkyPreset("晴空疏云", true, 2100.0f, 2150.0f, 0.3f, 8.7f, 0.1375f,
                60000.0f, 0.95f, 0.0f, 10.0f, false, 0.55f, 1.05f, 0.6f, 0.4f, 0.5f,
                false, 9500f, 0f, 1f, 1f, 1f, 1f, 1f),
        new SkyPreset("晴空疏云2", true, 2100.0f, 2150.0f, 0.48f, 0.1f, 0.1375f,
                60000.0f, 0.95f, 1.5f, 10.0f, false, 0.55f, 1.05f, 0.6f, 0.4f, 0.5f,
                false, 9500f, 0f, 1f, 1f, 1f, 1f, 1f),
        new SkyPreset("阴天1", true, 2100.0f, 2150.0f, 0.85f, 0.1f, 0.1375f,
                60000.0f, 0.95f, 1.5f, 10.0f, false, 0.55f, 1.05f, 0.6f, 0.4f, 0.5f,
                false, 9500f, 0f, 1f, 1f, 1f, 1f, 1f),
        new SkyPreset("阴天2", true, 2100.0f, 2150.0f, 0.85f, 3.65f, 0.1375f,
                60000.0f, 0.95f, 0.0f, 10.0f, false, 1.5f, 1.05f, 0.6f, 1.5f, 1.05f,
                false, 9500f, 0f, 1f, 1f, 1f, 1f, 1f),
        new SkyPreset("晴空疏云3（卷云）", true, 2096.0f, 2144.0f, 0.54f, 3.65f, 0.15f,
                60000.0f, 0.95f, 0.0f, 10.0f, false, 1.5f, 1.0500001f, 0.6f, 1.5f, 1.0500001f,
                true, 9100.0f, 0.15f, 1.85f, 0.9f, 1.05f, 1.0f, 1.6f),
        new SkyPreset("晴空卷云2", false, 2096.0f, 2144.0f, 0.54f, 3.65f, 0.15f,
                60000.0f, 0.95f, 0.0f, 10.0f, false, 1.5f, 1.0500001f, 0.6f, 1.5f, 1.0500001f,
                true, 9100.0f, -0.05f, 0.65f, 3.35f, 1.05f, 1.0f, 1.6f),
        new SkyPreset("万里无云", false, 2096.0f, 2144.0f, 0.54f, 3.65f, 0.15f,
                60000.0f, 0.95f, 0.0f, 10.0f, false, 1.5f, 1.0500001f, 0.6f, 1.5f, 1.0500001f,
                false, 9100.0f, -0.05f, 0.65f, 3.35f, 1.05f, 1.0f, 1.6f)
    };

    // Persistent snapshot IDs. Coverage alone also matches custom skies.
    public static boolean isOvercast(int id) { return id == 9 || id == 10; }

    public static int count() { return ALL.length; }
    public static SkyPreset get(int id) { return ALL[id - 1]; }
    public static int validMode(int mode) { return mode >= 1 && mode <= count() ? mode : 0; }
}
