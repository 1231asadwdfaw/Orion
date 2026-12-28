// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client;

import com.example.vulkan.NativeVulkan;
import it.unimi.dsi.fastutil.ints.Int2ObjectOpenHashMap;
import net.minecraft.client.multiplayer.ClientLevel;
import net.minecraft.world.entity.Entity;
import net.minecraft.world.entity.vehicle.boat.AbstractBoat;
import net.minecraft.world.level.entity.EntityTypeTest;
import net.minecraft.world.phys.AABB;

import java.util.ArrayList;

/** Collect surface contacts once per game tick, independently of camera visibility. */
public final class WaterEntityWakes {
    private static final EntityTypeTest<Entity, Entity> ALL = EntityTypeTest.forClass(Entity.class);
    private static final int MAX_BOATS = 8;
    // Leave headroom below the native eight impulses per 30 Hz step.
    private static final int BUDGET = 6;
    private final float[] boats = new float[MAX_BOATS * 5];
    private final ArrayList<Entity> nearby = new ArrayList<>();
    private final Int2ObjectOpenHashMap<Contact> contacts = new Int2ObjectOpenHashMap<>();
    private final float[] pulses = new float[BUDGET * 4];
    private int count, transitions;
    private ClientLevel world;
    private long lastTick = Long.MIN_VALUE;
    private float lastSurface = Float.NaN;

    private static final class Contact {
        double x, z, distance;
        long tick;
    }

    public void tick(ClientLevel level, Entity player, float surface,
                     byte[] mask, int centerX, int centerZ, int extent) {
        if (level == null || player == null) {
            world = null;
            contacts.clear();
            return;
        }
        long now = level.getGameTime();
        if (world == level && now == lastTick) return;
        boolean reset = world != level || now < lastTick || now - lastTick > 4 ||
                !Float.isFinite(lastSurface) || Math.abs(surface - lastSurface) > 0.65f;
        world = level;
        lastTick = now;
        lastSurface = surface;
        if (reset) contacts.clear();
        if (!Float.isFinite(surface) || surface < -500 || Math.abs(player.getY()-surface) > 32) {
            contacts.clear();
            NativeVulkan.updateWaterBoats(boats, 0);
            return;
        }

        double px = player.getX(), pz = player.getZ();
        int range = extent / 2;
        AABB box = new AABB(px-range, surface-3, pz-range, px+range, surface+2, pz+range);
        level.getEntities(ALL, box, e -> !e.isRemoved() && !e.isSpectator(), nearby);
        count = transitions = 0;
        int boatCount = 0;
        // Rotate admission under load so the first entities in a section cannot
        // monopolize the wake budget.
        int size = nearby.size();
        int start = size == 0 ? 0 : Math.floorMod(now, size);
        for (int i = 0; i < size; ++i) {
            Entity e = nearby.get((start + i) % size);
            if (e == player) continue; // Native player wake already includes entry/exit.
            double x = e.getX(), z = e.getZ();
            if (Math.abs(x-px) >= range || Math.abs(z-pz) >= range) continue;
            int id = e.getId();
            Contact old = contacts.get(id);
            AABB bounds = e.getBoundingBox();
            boolean boat = e instanceof AbstractBoat;
            boolean touching = bounds.minY <= surface + 0.16 && bounds.maxY >= surface - 0.12 &&
                    (e.isInWater() || (bounds.minY <= surface &&
                            wet(mask, centerX, centerZ, extent, x, z)));
            float width = Math.clamp(e.getBbWidth(), 0.15f, 2.5f);
            float radius = Math.min(1.45f, 0.39f + width * 0.53f);
            if (!touching) {
                if (old != null) {
                    pulse(old.x, old.z, boat ? -0.30f : -0.08f-0.06f*width, radius, true);
                    contacts.remove(id);
                } else if (e.yo >= surface && e.getY() < surface && bounds.maxY < surface-0.12) {
                    // Small fast projectiles can cross the entire surface between ticks.
                    double f = (e.yo-surface)/(e.yo-e.getY());
                    double ix = e.xo+(x-e.xo)*f, iz = e.zo+(z-e.zo)*f;
                    if (wet(mask, centerX, centerZ, extent, ix, iz))
                        pulse(ix, iz, 0.27f, radius, true);
                }
                continue;
            }

            boolean continuousBoat = boat && boatCount < MAX_BOATS;
            if (continuousBoat) {
                int b = boatCount++ * 5;
                boats[b] = (float)x;
                boats[b+1] = (float)z;
                boats[b+2] = (float)(e.getDeltaMovement().x * 20);
                boats[b+3] = (float)(e.getDeltaMovement().z * 20);
                boats[b+4] = 1.5f;
            }
            if (old == null) {
                old = new Contact();
                contacts.put(id, old);
                // Loading an already populated pond must not cause a mass splash.
                if ((!reset && (x != e.xo || z != e.zo || e.getY() != e.yo || e.tickCount <= 1))
                        || e.yo > surface + 0.05) {
                    float speed = (float)Math.min(3.0, Math.abs(e.yo-e.getY()));
                    pulse(x, z, (boat ? 0.50f : 0.20f+0.10f*width) + 0.09f*speed,
                            boat ? 1.8f : radius, true);
                }
            } else if (!continuousBoat) {
                double dx = x-old.x, dz = z-old.z;
                double step = Math.sqrt(dx*dx + dz*dz);
                if (step > 2.5) old.distance = 0;
                else if (step > 0.002) {
                    old.distance += step;
                    double spacing = 0.18 + 0.13*width;
                    if (old.distance >= spacing) {
                        float strength = (0.085f + 0.065f*width) *
                                (float)Math.min(1.35, 0.55 + step*4.0);
                        pulse(x, z, strength, radius, false);
                        old.distance %= spacing;
                    }
                }
            }
            old.x = x;
            old.z = z;
            old.tick = now;
        }
        nearby.clear();
        var it = contacts.int2ObjectEntrySet().fastIterator();
        while (it.hasNext()) if (it.next().getValue().tick != now) it.remove();
        for (int i = 0; i < count*4; i += 4)
            NativeVulkan.queueWaterImpulse(pulses[i], pulses[i+1], pulses[i+2], pulses[i+3]);
        NativeVulkan.updateWaterBoats(boats, boatCount);
    }

    private static boolean wet(byte[] mask, int centerX, int centerZ, int extent, double x, double z) {
        int mx = (int)Math.floor(x) - centerX + extent/2;
        int mz = (int)Math.floor(z) - centerZ + extent/2;
        return mx >= 0 && mz >= 0 && mx < extent && mz < extent &&
                mask[(mz * extent + mx) * 4 + 3] != 0;
    }

    // Keep entry/exit events at the front. Coalesce stacked items and mobs
    // without summing their energy into an unbounded wave.
    private void pulse(double x, double z, float strength, float radius, boolean transition) {
        if (count == BUDGET && (!transition || transitions == BUDGET)) return;
        for (int i = 0; i < count*4; i += 4) {
            double dx = x-pulses[i], dz = z-pulses[i+1];
            if (dx*dx + dz*dz >= 0.16) continue;
            if (Math.abs(strength) > Math.abs(pulses[i+2])) pulses[i+2] = strength;
            pulses[i+3] = Math.max(pulses[i+3], radius);
            if (transition && i >= transitions*4) {
                int firstWake = transitions++ * 4;
                for (int j = 0; j < 4; j++) {
                    float tmp = pulses[firstWake+j];
                    pulses[firstWake+j] = pulses[i+j];
                    pulses[i+j] = tmp;
                }
            }
            return;
        }
        int index = transition ? transitions++ : count;
        if (index < count && count < BUDGET)
            System.arraycopy(pulses, index*4, pulses, count*4, 4);
        count = Math.min(count+1, BUDGET);
        pulses[index*4] = (float)x;
        pulses[index*4+1] = (float)z;
        pulses[index*4+2] = strength;
        pulses[index*4+3] = radius;
    }
}
