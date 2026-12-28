// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client;

/** One render-frame sample. World precipitation is classified per column.
 * Forced rain and snow bypass biome type but never the precipitation ceiling.
 */
public record WeatherFrame(float world, float rain, float snow, float thunder,
                           float wind, float coverage, float overrideWeight,
                           float fogMultiplier, float dust) {
    private record Preset(float coverage, float fog, float rain, float snow,
                          float dust, float thunder, float wind) {}
    private static final Preset[] PRESETS = {
        new Preset(0.46f, 0.00f, 0.00f, 0.00f, 0.00f, 0.00f, 0.20f), // 0: Follow MC World
        new Preset(0.10f, 0.00f, 0.00f, 0.00f, 0.00f, 0.00f, 0.20f), // 1: Clear_Skies
        new Preset(0.38f, 0.10f, 0.00f, 0.00f, 0.00f, 0.00f, 0.20f), // 2: Partly_Cloudy
        new Preset(0.50f, 0.10f, 0.00f, 0.00f, 0.00f, 0.00f, 0.25f), // 3: Cloudy
        new Preset(0.75f, 0.15f, 0.00f, 0.00f, 0.00f, 0.00f, 0.30f), // 4: Overcast
        new Preset(0.35f, 1.00f, 0.00f, 0.00f, 0.00f, 0.00f, 0.10f), // 5: Foggy
        new Preset(0.60f, 0.15f, 0.30f, 0.00f, 0.00f, 0.10f, 0.20f), // 6: Rain_Light
        new Preset(0.75f, 0.30f, 0.70f, 0.00f, 0.00f, 0.40f, 0.30f), // 7: Rain
        new Preset(0.80f, 0.65f, 1.00f, 0.00f, 0.00f, 1.00f, 1.00f), // 8: Rain_Thunderstorm
        new Preset(0.60f, 0.30f, 0.00f, 0.30f, 0.00f, 0.00f, 0.10f), // 9: Snow_Light
        new Preset(0.85f, 0.50f, 0.00f, 0.60f, 0.00f, 0.00f, 0.40f), // 10: Snow
        new Preset(1.00f, 1.00f, 0.00f, 1.00f, 0.00f, 0.00f, 1.00f), // 11: Snow_Blizzard
        new Preset(0.08f, 0.10f, 0.00f, 0.00f, 1.00f, 0.00f, 0.10f), // 12: Sand_Dust_Calm
        new Preset(0.10f, 0.10f, 0.00f, 0.00f, 1.00f, 0.00f, 1.00f), // 13: Sand_Dust_Storm
    };

    public static final WeatherFrame DRY = new WeatherFrame(0,0,0,0,0,0,0,1,0);

    public float total() { return Math.min(1, world + rain + snow); }
    public float liquid(boolean rainyBiome) { return rain + (rainyBiome ? world : 0); }
    public float frozen(boolean snowyBiome) { return snow + (snowyBiome ? world : 0); }

    // Use a stable spatial sample while fading between precipitation types.
    // The grid already uses total() for density, so this only partitions it.
    int column(boolean rainyBiome, boolean snowyBiome, float sample) {
        float amount = sample * total();
        float water = liquid(rainyBiome);
        if (amount < water) return 1;
        return amount < water + frozen(snowyBiome) ? 2 : 0;
    }

    /** Interpolate the preset contribution, leaving the live world signal unsmoothed. */
    static final class Transition {
        private int active = -1;
        private double progress;
        private float weight, startWeight;
        private Preset start, mixed;

        WeatherFrame advance(int id, float duration, float dt, float worldRain,
                             float worldThunder, float baseWind) {
            id = Math.clamp(id, 0, PRESETS.length - 1);
            Preset p = PRESETS[id];
            if (id != active) {
                progress = active < 0 ? 1 : 0;
                active = id;
                start = mixed == null ? p : mixed;
                startWeight = weight;
            }
            if (progress < 1) {
                progress = Math.min(1, progress + Math.clamp(dt, 0f, .25f) / Math.max(.5f, duration));
            }
            float t = (float)(progress * progress * (3 - 2 * progress));
            float target = id == 0 ? 0 : 1;
            weight = startWeight * (1 - t) + target * t;
            // Keep the last manual preset while fading back to world weather.
            // Re-entering manual mode from a fully unweighted state needs no old preset.
            if (target > 0) {
                float fraction = weight > 0 ? t / weight : 1;
                mixed = fraction >= 1 ? p : new Preset(
                        mix(start.coverage, p.coverage, fraction),
                        mix(start.fog, p.fog, fraction),
                        mix(start.rain, p.rain, fraction),
                        mix(start.snow, p.snow, fraction),
                        mix(start.dust, p.dust, fraction),
                        mix(start.thunder, p.thunder, fraction),
                        mix(start.wind, p.wind, fraction));
            } else {
                mixed = start;
            }
            float follow = 1 - weight;
            return new WeatherFrame(follow * worldRain, weight * mixed.rain, weight * mixed.snow,
                    follow * worldThunder + weight * mixed.thunder,
                    follow * baseWind + weight * (.30f + 2.20f * mixed.wind),
                    weight * mixed.coverage, weight,
                    1 + weight * (mixed.fog * 4.5f + mixed.dust * 2.5f), weight * mixed.dust);
        }

        private static float mix(float from, float to, float t) {
            return from * (1 - t) + to * t;
        }
    }
}
