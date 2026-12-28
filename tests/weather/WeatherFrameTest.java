// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client;

// Standalone, no Minecraft runtime needed. Compile alongside WeatherFrame.java.
public final class WeatherFrameTest {
    private static void check(boolean test, String message) {
        if (!test) throw new AssertionError(message);
    }

    private static WeatherFrame sample(int id, float world) {
        return new WeatherFrame.Transition().advance(id, 1, 0, world, world, .6f);
    }

    public static void main(String[] args) {
        float[] amounts = {1,0,0,0,0,0,.3f,.7f,1,.3f,.6f,1,0,0};
        for (int id = 0; id < amounts.length; id++) {
            WeatherFrame w = sample(id, 1);
            check(w.total() == amounts[id], "preset " + id);
            if (id > 0) {
                for (int biome = 0; biome < 3; biome++) {
                    int type = w.column(biome == 1, biome == 2, .5f);
                    int expected = id >= 6 && id <= 8 ? 1 : id >= 9 && id <= 11 ? 2 : 0;
                    check(type == expected, "forced column " + id);
                }
            }
        }
        WeatherFrame world = sample(0, .8f);
        check(world.column(false, false, .2f) == 0, "dry biome");
        check(world.column(true, false, .8f) == 1, "rain biome");
        check(world.column(false, true, .5f) == 2, "snow biome");
        check(world.liquid(false) == 0 && world.frozen(true) == .8f, "cold water");
        check(sample(1,1).thunder() == 0, "clear over storm");
        check(sample(8,0).liquid(false) == 1 && sample(8,0).thunder() == 1, "storm over clear");
        check(sample(11,1).liquid(true) == 0 && sample(11,1).frozen(false) == 1, "blizzard over rain");

        for (int fps : new int[]{20,30,60,144}) {
            var tr = new WeatherFrame.Transition();
            WeatherFrame w = tr.advance(8, 2, 0, 0, 0, .6f);
            for (int i = 1; i <= 2 * fps; i++) {
                float last = w.rain();
                w = tr.advance(11, 2, 1f/fps, 0, 0, .6f);
                check(w.rain() <= last && Math.abs(1-w.total()) < 1e-5, "continuous storm");
                if (i == fps) {
                    check(Math.abs(w.rain() - .5f) < 1e-5, "midway");
                    check(w.column(false,false,.25f) == 1 && w.column(false,false,.75f) == 2, "mixed");
                }
            }
            check(w.liquid(true) == 0 && w.snow() == 1 && w.thunder() == 0, "no residual rain");
            for (int i = 0; i < fps; i++) w = tr.advance(0, 1, 1f/fps, .4f, .2f, .6f);
            check((w.overrideWeight() == 0 && w.world() == .4f
                    && w.thunder() == .2f && w.snow() == 0 && w.wind() == .6f), "return to world");
            w = tr.advance(0, 1, 0, 0, 0, .5f);
            check(w.total() == 0 && w.wind() == .5f, "live world");
            w = tr.advance(8, 1, .25f, 0, 0, .5f);
            check(tr.advance(11, 1, 0, 0, 0, .5f).equals(w), "no jump when interrupted");
        }
        for (int from = 0; from < 14; from++) {
            for (int to = 0; to < 14; to++) {
                var tr = new WeatherFrame.Transition();
                var first = tr.advance(from, 1, 0, .7f, .7f, .6f);
                check(first.equals(tr.advance(to, 1, 0, .7f, .7f, .6f)), "switch jump");
                WeatherFrame end = first;
                for (int step = 0; step < 60; step++) {
                    end = tr.advance(to, 1, 1f/60, .7f, .7f, .6f);
                    check(end.total() >= 0 && end.total() <= 1, "bounded precipitation");
                    check(end.rain() >= 0 && end.snow() >= 0, "negative rain/snow");
                }
                check(end.equals(sample(to,.7f)), "endpoint " + from + " -> " + to);
            }
        }
        System.out.println("PASS: 196 switches,  14 presets, biome routing, liquid/snow separation and 20/30/60/144 FPS transitions");
    }
}
