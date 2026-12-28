// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.ctm;

/** Face-local bits: left, right, top, bottom, TL, TR, BL, BR. */
final class CtmLayout {
    static final int[] MASK = {
        0x00,0x02,0x03,0x01,0x0a,0x09,0x0e,0x0b,0x2f,0x8f,0x5f,0x3f,
        0x08,0x8a,0xcb,0x49,0x06,0x05,0x07,0x0d,0x1f,0x4f,0xcf,0xaf,
        0x0c,0xae,0xff,0x5d,0x8e,0x4b,0x2e,0x8b,0x7f,0xbf,0x6f,0x9f,
        0x04,0x26,0x37,0x15,0x27,0x1d,0x17,0x4d,0xdf,0xef,0x0f
    };
    private static final int[] INDEX = new int[256];
    static {
        for (int i = 0; i < MASK.length; i++) INDEX[MASK[i]] = i;
    }

    static int index(int mask) {
        if ((mask & 5) != 5) mask &= ~16;
        if ((mask & 6) != 6) mask &= ~32;
        if ((mask & 9) != 9) mask &= ~64;
        if ((mask & 10) != 10) mask &= ~128;
        return INDEX[mask];
    }

    static int compact(int mask, int quadrant) {
        boolean x = (mask & (1 << (quadrant & 1))) != 0;
        boolean y = (mask & (4 << (quadrant >> 1))) != 0;
        if (!x) return y ? 2 : 0;
        if (!y) return 3;
        return (mask & (16 << quadrant)) != 0 ? 1 : 4;
    }
}
