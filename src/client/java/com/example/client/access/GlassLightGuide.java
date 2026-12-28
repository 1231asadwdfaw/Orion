// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.access;

import java.nio.ByteBuffer;

/** Bake straight glass guides into the renderer's emitter page, never the game light map. */
public final class GlassLightGuide {
    private GlassLightGuide() {}

    // Section order is X,Z,Y. The direction index is shared with rgen_glass_primary.
    private static final int[] STEP = {1, -1, 256, -256, 16, -16};
    private static final int[] SHIFT = {0, 8, 4};
    private static final int STAINED = 1 << 26;

    public static void bake(ByteBuffer words) {
        for (int i = 0; i < 4096; i++) {
            int lamp = words.getInt(i * 4);
            // Only solid emitters. A baked tip is class 2 and cannot seed another run.
            if ((lamp & 3) != 1 || (lamp & 60) == 0) continue;
            for (int face = 0; face < 6; face++) {
                int axis = face >> 1;
                int coord = (i >> SHIFT[axis]) & 15;
                int room = (face & 1) == 0 ? 15 - coord : coord;
                // Require a known open exit in this snapshot. No neighbor loads or stale tips.
                if (room < 4) continue;
                int step = STEP[face];
                int first = words.getInt((i + step) * 4);
                if (!glass(first)) continue;
                // Filter once per continuous dye, keeping precision until the cap.
                int previous = 0;
                float red = 1, green = 1, blue = 1;
                boolean filtered = false;
                for (int n = 1; n <= room; n++) {
                    int pos = i + step * n;
                    int w = words.getInt(pos * 4);
                    if (w == 0 && n >= 4) {
                        int tip = (pos - step) * 4;
                        int level = (lamp >> 2) & 15;
                        int output = Math.max(1, (level * (32 - n) + 20) / 40);
                        // Same direction order for neutral (16..21) and filtered (24..29) caps.
                        // Preserve the actual stained flag for glass visibility queries.
                        int cap = words.getInt(tip) & 0x07fff803;
                        if (filtered) {
                            int rgb = Math.round(red * 31) | (Math.round(green * 31) << 5)
                                    | (Math.round(blue * 31) << 10);
                            if (rgb == 0) break;
                            cap = (cap & (STAINED | 3)) | (rgb << 11);
                        }
                        int tag = (filtered ? 24 : 16) + face;
                        words.putInt(tip, cap | (tag << 27) | (lamp & 0x7c0) | (output << 2));
                        break;
                    }
                    if (!glass(w) || !narrow(words, pos, axis)) break;
                    int dye = (w & STAINED) == 0 ? 0 : (w >>> 11) & 0x7fff;
                    if (dye != 0 && dye != previous) {
                        int r = dye & 31, g = (dye >> 5) & 31, b = dye >> 10;
                        if (Math.min(r, Math.min(g, b)) < 28) {
                            red *= r / 31f;
                            green *= g / 31f;
                            blue *= b / 31f;
                            filtered = true;
                        }
                    }
                    previous = dye;
                }
            }
        }
    }

    private static boolean glass(int w) {
        return (w & 63) == 2 && (w >>> 27) == 1;
    }

    private static boolean narrow(ByteBuffer words, int pos, int axis) {
        for (int side = 0; side < 3; side++) {
            if (side == axis) continue;
            int coord = (pos >> SHIFT[side]) & 15;
            int stride = 1 << SHIFT[side];
            if (coord > 0 && glass(words.getInt((pos - stride) * 4))) return false;
            if (coord < 15 && glass(words.getInt((pos + stride) * 4))) return false;
        }
        return true;
    }
}
