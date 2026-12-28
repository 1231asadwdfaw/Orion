// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client;

import com.example.client.config.SkyPreset;
import java.util.HashSet;
import java.util.Random;

// Standalone: compile alongside SkyPreset, SkyCycle and WeatherFrame. No Minecraft runtime.
public final class WeatherFrameTest {
    private static void check(boolean test, String message) {
        if (!test) throw new AssertionError(message);
    }

    private static final class Draws extends Random {
        int calls;
        @Override public int nextInt(int bound) {
            check(bound == 13, "one slot per sky");
            return calls++ % bound;
        }
    }

    public static void main(String[] args) {
        check(SkyPreset.count() == 13, "preset count");
        var names = new HashSet<String>();
        var random = new Draws();
        var cycle = new SkyCycle(random);
        for (int id = 1; id <= 13; id++) {
            var p = SkyPreset.get(id);
            check(SkyPreset.isOvercast(id) == (p.name().equals("阴天1") || p.name().equals("阴天2")),
                    "overcast gate " + id);
            check(names.add(p.name()), "duplicate " + p.name());
            check(p.cirrus() == (id == 11 || id == 12), "cirrus " + id);
            check(p.enabled() == (id <= 11), "volume " + id);
            check(cycle.advance(0, 5, 1) == id, "automatic " + id);
            check(cycle.advance(0, 5, 5999) == id, "early switch");
            check(cycle.advance(0, 5, 0) == id, "paused");
        }
        check(random.calls == 13, "draw count");
        for (int id = 1; id <= 13; id++) {
            check(cycle.advance(id, 1, 0) == id, "manual selection");
            check(cycle.advance(id, 1, 1000000) == id, "manual lock");
        }
        check(random.calls == 13, "random during manual");
        check(cycle.advance(0, 1, 0) == 1, "resume");
        check(cycle.advance(0, 1, 1200) == 2, "one minute");
        check(SkyPreset.validMode(-1) == 0 && SkyPreset.validMode(14) == 0, "invalid mode");
        check(WeatherFrame.DRY.total() == 0, "dry frame");
        for (int id = 1; id <= SkyPreset.count(); id++) {
            var sky = SkyPreset.get(id);
            float cover = sky.enabled() ? sky.coverage() : 0;
            float gray = SkyPreset.isOvercast(id) ? 1 : 0;
            var wet = WeatherFrame.fromWorld(1, 0, 1, cover, 0, gray);
            check(wet.total() == 1 && wet.coverage() >= .899f && wet.thunder() == 0, "rain " + id);
            var storm = WeatherFrame.fromWorld(.7f, .5f, 1, cover, 0, gray);
            check(storm.total() == .7f && storm.thunder() == .5f, "thunder " + id);
            var clear = WeatherFrame.fromWorld(0, 0, 1, cover, 0, gray);
            check(clear.total() == 0 && clear.coverage() == cover, "clear " + id);
        }
        int[] counts = new int[13];
        cycle = new SkyCycle(new Random(20261224));
        for (int i = 0; i < 130000; i++) counts[cycle.advance(0, 5, 6000) - 1]++;
        for (int count : counts) check(Math.abs(count - 10000) < 500, "sampling bias");
        System.out.println("PASS: " + java.util.Arrays.toString(counts));
    }
}
