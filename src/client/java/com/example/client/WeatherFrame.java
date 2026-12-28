// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client;

/** Sky transitions affect cloud cover but never generate or suppress world rain. */
public record WeatherFrame(float total, float thunder, float wind, float coverage,
                           float mistWeight, float overcast) {
    public static final WeatherFrame DRY = new WeatherFrame(0, 0, 0, 0, 0, 0);

    static WeatherFrame fromWorld(float rain, float thunder, float wind,
                                  float coverage, float mist, float overcast) {
        float cover = coverage + Math.max(0, .90f - coverage) * rain;
        return new WeatherFrame(rain, thunder, wind, cover, mist, Math.max(overcast, rain));
    }
}
