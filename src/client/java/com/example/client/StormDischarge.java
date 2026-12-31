// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client;

import com.example.vulkan.NativeVulkan;
import net.minecraft.client.Minecraft;
import net.minecraft.client.multiplayer.ClientLevel;
import net.minecraft.world.entity.LightningBolt;
import net.minecraft.world.level.levelgen.Heightmap;
import java.lang.ref.WeakReference;
import java.util.concurrent.ThreadLocalRandom;

/** Render-only discharges. Never spawns entities or changes level weather. */
public final class StormDischarge {
    private StormDischarge() {}
    private static WeakReference<ClientLevel> world = new WeakReference<>(null);
    private static long lastTick = -1;
    private static double start, next, lastTime;
    private static int kind, serial, boltId, seed;
    private static float x, y, z, fx, fz;
    private static volatile float rainLight;
    static boolean connectTrunk() { return kind == 4 && rainLight > 0f; }
    static float rainLight() { return rainLight; }

    public static void update(Minecraft mc, boolean overworld, WeatherFrame weather, float[] view) {
        rainLight=0;
        ClientLevel level = mc.level;
        if (!overworld || level == null || weather.total() <= .01f ||
                weather.thunder() <= .01f || !level.isThundering()) {
            kind = 0;
            lastTick = -1;
            return;
        }
        long tick = level.getGameTime();
        double now = (tick + Math.clamp(mc.getDeltaTracker().getGameTimeDeltaPartialTick(false),0f,1f)) * .05;
        if (world.get() != level || lastTick < 0 || tick < lastTick || now-lastTime > 2.) {
            world = new WeakReference<>(level);
            lastTick = -1;
            boltId = Integer.MIN_VALUE;
            serial = kind = 0;
            next = now + .8;
        }
        lastTime = now;
        if (tick != lastTick) {
            lastTick = tick;
            // The vanilla entity takes priority. The existing renderer owns its lower bolt.
            for (var e : level.entitiesForRendering()) {
                if (e instanceof LightningBolt && e.getId() > boltId && !e.isRemoved()) {
                    boltId = e.getId();
                    begin(4, now, view, (float)e.getX(), (float)e.getY(), (float)e.getZ());
                }
            }
            // A real bolt owns its bright phase but never restarts the cloud clock.
            if (now >= next && (kind != 4 || now-start >= .65)) {
                int type = 1 + serial++ % 3;
                float len = (float)Math.hypot(view[8],view[10]);
                int bx = (int)Math.floor(view[12] - (len > .01f ? view[8]/len : 0f)*96);
                int bz = (int)Math.floor(view[14] - (len > .01f ? view[10]/len : -1f)*96);
                int by = 0;
                if (type == 3) {
                    if (level.hasChunk(bx >> 4,bz >> 4)) {
                        by = level.getHeight(Heightmap.Types.MOTION_BLOCKING,bx,bz);
                        if (by <= level.getMinY()) type = 1;
                    } else type = 1;
                }
                begin(type,now+.15,view,bx+.5f,by,bz+.5f);
            }
        }
        if (kind != 0 && now-start < 1.5)
            rainLight=NativeVulkan.setCloudStorm(kind,seed,(float)(now-start),x,y,z,fx,fz);
    }

    private static void begin(int type,double time,float[] view,float bx,float by,float bz) {
        var rng=ThreadLocalRandom.current();
        kind=type;
        start=time;
        if (type != 4) next=time+rng.nextDouble(4.3,8.2);
        seed=rng.nextInt(1,65536);
        double angle=Math.atan2(-view[8],-view[10])+rng.nextDouble(-.35,.35);
        fx=(float)Math.sin(angle);
        fz=(float)Math.cos(angle);
        x=type>=3?bx:view[12];
        y=type>=3?by:view[13];
        z=type>=3?bz:view[14];
    }
}
