// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client;

import com.example.client.config.SkyPreset;
import java.util.random.RandomGenerator;

/** Mode 0 is the scheduler, never a candidate. Time is measured in active world ticks. */
final class SkyCycle {
    private final RandomGenerator random;
    private int mode = -1;
    private int active;
    private long elapsed;

    SkyCycle(RandomGenerator random) { this.random = random; }
    int active() { return active; }

    int advance(int requested, int minutes, long ticks) {
        requested = SkyPreset.validMode(requested);
        elapsed += Math.max(0L, ticks);
        if (mode != requested || (requested == 0 && elapsed >= 1200L * minutes)) {
            mode = requested;
            elapsed = 0;
            active = mode == 0 ? 1 + random.nextInt(SkyPreset.count()) : mode;
        }
        return active;
    }
}
