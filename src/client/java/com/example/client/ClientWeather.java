// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client;

import com.example.client.config.RTXSettingsConfig;
import java.lang.ref.WeakReference;
import net.minecraft.client.multiplayer.ClientLevel;
import net.minecraft.core.BlockPos;
import net.minecraft.world.level.Level;
import net.minecraft.world.level.biome.Biome;

/** Updated by GameRenderer before camera effects, native rendering and particle capture. */
public final class ClientWeather {
    private static WeakReference<ClientLevel> previous = new WeakReference<>(null);
    private static WeatherFrame.Transition transition = new WeatherFrame.Transition();
    private static long last;
    private static WeatherFrame current = WeatherFrame.DRY;
    private static float liquid, frozen;

    private ClientWeather() {}

    public static WeatherFrame advance(ClientLevel level, BlockPos camera) {
        if (level != previous.get()) {
            previous = new WeakReference<>(level);
            transition = new WeatherFrame.Transition();
        }
        long now = System.nanoTime();
        float dt = (now - last) * 1e-9f;
        last = now;
        liquid = frozen = 0;
        if (level == null || !level.dimension().equals(Level.OVERWORLD)) {
            return current = WeatherFrame.DRY;
        }
        current = transition.advance(RTXSettingsConfig.getUdwWeatherPreset(),
                RTXSettingsConfig.getUdwTransitionSeconds(), dt, level.getRainLevel(1),
                level.getThunderLevel(1), RTXSettingsConfig.getWindSettings().strength());
        var type = worldType(level, camera);
        liquid = current.liquid(type == Biome.Precipitation.RAIN);
        frozen = current.frozen(type == Biome.Precipitation.SNOW);
        return current;
    }

    public static WeatherFrame current() { return current; }
    public static float liquid() { return liquid; }
    public static float frozen() { return frozen; }

    private static Biome.Precipitation worldType(ClientLevel level, BlockPos pos) {
        return current.world() > 0 ? level.getPrecipitationAt(pos) : Biome.Precipitation.NONE;
    }

    static Biome.Precipitation precipitationAt(ClientLevel level, BlockPos pos) {
        var type = worldType(level, pos);
        if (current.overrideWeight() == 0) return type;
        int hash = pos.getX() * 0x9e3779b9 ^ pos.getZ() * 0x85ebca6b;
        hash = (hash ^ (hash >>> 16)) * 0x7feb352d;
        float sample = (hash >>> 8) * 0x1.0p-24f;
        return switch (current.column(type == Biome.Precipitation.RAIN,
                type == Biome.Precipitation.SNOW, sample)) {
            case 1 -> Biome.Precipitation.RAIN;
            case 2 -> Biome.Precipitation.SNOW;
            default -> Biome.Precipitation.NONE;
        };
    }
}
