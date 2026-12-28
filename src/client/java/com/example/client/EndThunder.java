// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client;

import net.minecraft.client.Minecraft;
import net.minecraft.client.resources.sounds.SimpleSoundInstance;
import net.minecraft.client.resources.sounds.SoundInstance;
import net.minecraft.resources.Identifier;
import net.minecraft.sounds.SoundSource;
import net.minecraft.util.RandomSource;

// Same session epoch and weather units as Frame.cpp and EndBelt.h.
public final class EndThunder {
    private EndThunder() {}
    private static double epoch = Double.NaN;
    private static double last = Double.NaN;
    private static SimpleSoundInstance playing;
    private static double lastRoll = Double.NEGATIVE_INFINITY;
    // Atlas coordinates and radii from BakeIceGiant.storm.
    private static final int[][] CELLS = {
        {260,1290,136},{610,1040,99},{1220,1195,46},{1360,900,132},
        {1800,870,62},{2170,1140,78},{2390,810,141},{2610,1300,92},
        {3140,858,152},{3260,1178,58},{3860,905,86}
    };

    private static float fract(float x) { return x - (float)Math.floor(x); }

    private static float spark(float id) {
        float h = fract(id * .1031f);
        h *= h + 33.33f;
        return fract(h * (h + h));
    }

    // Test the delayed onset of an active iceEyewall slot. Use the orbital
    // subpoint at emission, not camera yaw, so turning never starts a roll.
    static boolean nearbyRoll(double previous, double time) {
        double delayed = time - 1.55;
        double days = delayed / 13200.;
        double orbit = days * 86400. * Math.sqrt(5794556.4 / Math.pow(1.055 * 25362., 3));
        double lon = Math.atan2(Math.sin(orbit), Math.cos(.27) * Math.cos(orbit))
                   - days * Math.PI / -.71833 - 866. * Math.PI / 2048.;
        double lat = Math.asin(Math.sin(.27) * Math.cos(orbit));
        for (int[] cell : CELLS) {
            float phase = fract(cell[0] * .0137f);
            double slot = Math.floor(delayed / 1.6 + phase);
            if (previous - 1.55 >= (slot - phase) * 1.6) continue;
            float key = (float)(slot - 3000. * Math.floor(slot / 3000.)) + 3f * cell[0];
            if (spark(key + 19f) < .35f || spark(key + 11f) < .38f) continue;
            double dx = Math.IEEEremainder(lon * 2048. / Math.PI + 2048. - cell[0], 4096.);
            double dy = lat * 2048. / Math.PI + 1024. - cell[1];
            if (Math.hypot(dx * Math.cos(lat), dy) < 99. + .55 * cell[2]) return true;
        }
        return false;
    }

    public static void update(Minecraft game, boolean inEnd, double day) {
        if (!inEnd) {
            if (playing != null) game.getSoundManager().stop(playing);
            playing = null;
            lastRoll = Double.NEGATIVE_INFINITY;
            last = Double.NaN;
            return;
        }
        if (Double.isNaN(epoch)) epoch = day;
        double time = (day - epoch) * 900.0;
        double previous = last;
        last = time;
        if (time < previous || time - previous > 1.5) lastRoll = Double.NEGATIVE_INFINITY;
        if (!(time > previous) || time - previous > 1.5) return;
        double slot = Math.floor(time / 32.0);
        double cycle = slot - 150.0 * Math.floor(slot / 150.0);
        double peak = 32.0 * slot + 10.0 + 5.0 * Math.sin(cycle * 13.71);
        double arrival = peak + 1.65 + .36 * Math.sin(cycle * 2.401);
        boolean major = previous < arrival && time >= arrival;
        // Keep a quiet gap before the next major event and avoid stacking tails.
        if (!major && (time - lastRoll < 10.5 || (arrival > time && arrival - time < 7.5)
                || !nearbyRoll(previous, time))) return;
        lastRoll = time;
        if (playing != null) game.getSoundManager().stop(playing);
        float volume = major ? .43f : .28f;
        playing = new SimpleSoundInstance(
                Identifier.fromNamespaceAndPath("orion", "end.distant_thunder"),
                SoundSource.AMBIENT, volume, 1.0f, RandomSource.create(), false, 0,
                SoundInstance.Attenuation.NONE, 0.0, 0.0, 0.0, true);
        var result = game.getSoundManager().play(playing);
        System.out.println("[ORION-END-THUNDER] kind=" + (major ? "super" : "eyewall")
                + " weather=" + time + " volume=" + volume + " result=" + result);
    }
}
