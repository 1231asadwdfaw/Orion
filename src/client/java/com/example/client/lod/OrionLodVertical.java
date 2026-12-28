// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.lod;

import java.util.Arrays;
import java.util.Locale;

/** Vertical runs for surface LODs. Only cells with a confirmed opening allocate a profile. */
final class OrionLodVertical {
    static final int TOP = -1;
    private static final int MIN_GAP = 2;

    interface Source {
        // Zero means the entire sampled footprint at this height is air.
        int row(int x, int z, int span, int y);
    }

    final Source[] sources = new Source[1024];
    final Profile[] profiles = new Profile[1024];
    private final int minY;
    private int[] scratch = new int[128];
    private final Stats stats = new Stats();
    private final long start = System.nanoTime();
    private long buildStart;

    OrionLodVertical(int minY) {
        this.minY = minY;
    }

    static final class Profile {
        final int top, base, oldBottom;
        final int[] rows;
        final long[] emitted;
        Profile(int top, int oldBottom, int[] rows) {
            this.top = top;
            this.base = top - rows.length + 1;
            this.oldBottom = oldBottom;
            this.rows = rows;
            this.emitted = new long[(rows.length + 63) >>> 6];
        }

        void mark(int y) {
            int i = top - y;
            emitted[i >>> 6] |= 1L << (i & 63);
        }

        boolean has(int i) {
            return (emitted[i >>> 6] & (1L << (i & 63))) != 0;
        }

        void audit(Stats s) {
            int last = 0;
            boolean clear = true;
            for (int i = 0; i < rows.length; i++) {
                boolean present = has(i);
                if (present && top - i < oldBottom) s.added++;
                if (!present && top - i >= oldBottom) s.removed++;
                if (rows[i] == 0) {
                    clear &= !present;
                    continue;
                }
                if (i - last > MIN_GAP) {
                    if (clear && has(last) && present) s.kept++;
                }
                last = i;
                clear = true;
            }
        }
    }

    void beginBuild() {
        buildStart = System.nanoTime();
        stats.sampleNs = buildStart - start;
    }

    int resolve(int idx, int step, int top, int bottom) {
        stats.baseVox += top - bottom + 1;
        Source src = sources[idx];
        if (src == null || top <= minY) return bottom;
        stats.scanned++;
        int span = Math.min(step, 16);
        int x = (idx * step) & 15, z = ((idx >> 5) * step) & 15;
        int depth = top - minY;
        if (scratch.length <= depth) scratch = new int[depth + 1];
        // Check the complete skirt plus thin structures inside flat bridge decks.
        // Follow a gap past the old 64-block cap until real terrain or the world floor.
        int limit = Math.min(depth, Math.max(12, top - bottom + 1));
        int end = top - bottom;
        int firstGap = -1, lastSolid = 0;
        scratch[0] = TOP;
        for (int i = 1; i <= depth; i++) {
            int value = src.row(x, z, span, top - i);
            scratch[i] = value;
            if (value != 0) {
                int gap = i - lastSolid - 1;
                if (gap >= MIN_GAP) {
                    // Count source pairs before constructing the output profile.
                    // The old solid skirt could include both ends but filled the air.
                    stats.gaps++;
                    if (top - i >= bottom) stats.oldBoth++;
                    if (firstGap < 0) firstGap = lastSolid + 1;
                    end = Math.max(end, i);
                } else if (gap == 1) {
                    // Close single-block cracks, as in the original terrain shell.
                    scratch[i - 1] = scratch[lastSolid];
                }
                lastSolid = i;
                if (i >= limit) break;
            }
        }
        // A loaded empty world below a platform has no lower surface to restore.
        if (lastSolid < end && depth - lastSolid >= MIN_GAP) {
            end = lastSolid;
            stats.voidCuts++;
            if (firstGap < 0) firstGap = end + 1;
        }
        if (firstGap < 0) return bottom;
        Arrays.fill(scratch, 0, firstGap, TOP);
        Profile profile = new Profile(top, bottom, Arrays.copyOf(scratch, end + 1));
        profiles[idx] = profile;
        stats.removed += Math.max(0, profile.base - bottom);
        stats.split++;
        return profile.base;
    }

    void water() { stats.baseVox++; }

    void finishScan() { stats.scanNs = System.nanoTime() - buildStart; }

    void finishBuild(int actual, int bricks) {
        for (Profile profile : profiles) if (profile != null) profile.audit(stats);
        stats.vox = actual;
        stats.bricks = bricks;
        stats.buildNs = System.nanoTime() - buildStart;
    }

    private static final class Stats {
        long scanned, split, gaps, kept, oldBoth, voidCuts, added, removed, baseVox, vox, bricks;
        long sampleNs, scanNs, buildNs, builds, hits, lastPrint, maxNs;
    }

    private static final Stats[] totals = new Stats[7];

    static synchronized void record(int level, OrionLodVertical column) {
        Stats t = totals[level];
        if (t == null) totals[level] = t = new Stats();
        if (column == null) { t.hits++; return; }
        Stats s = column.stats;
        t.builds++;
        t.scanned += s.scanned; t.split += s.split; t.gaps += s.gaps; t.kept += s.kept;
        t.oldBoth += s.oldBoth; t.voidCuts += s.voidCuts;
        t.added += s.added; t.removed += s.removed; t.baseVox += s.baseVox; t.vox += s.vox;
        t.bricks += s.bricks; t.sampleNs += s.sampleNs; t.scanNs += s.scanNs; t.buildNs += s.buildNs;
        t.maxNs = Math.max(t.maxNs, s.sampleNs + s.buildNs);
    }

    static synchronized void report(boolean reset) {
        for (int level = 2; level < totals.length; level++) {
            Stats t = totals[level];
            if (reset) totals[level] = null;
            if (t == null || t.lastPrint == t.builds + t.hits) continue;
            t.lastPrint = t.builds + t.hits;
            double ms = 1e-6 / Math.max(1L, t.builds);
            System.out.println(String.format(Locale.ROOT,
                "[LOD-VERTICAL] lod=%d built=%d cache=%d scanned=%d split=%d voidCuts=%d gaps=%d oldBoth=%d kept=%d keepPct=%.2f " +
                "baseVox=%d actualVox=%d added=%d removed=%d net=%d balanced=%b bricks=%d sampleMs=%.3f scanMs=%.3f buildMs=%.3f totalMs=%.3f maxMs=%.3f",
                level,t.builds,t.hits,t.scanned,t.split,t.voidCuts,t.gaps,t.oldBoth,t.kept,
                t.gaps == 0 ? -1.0 : 100.0*t.kept/t.gaps,t.baseVox,t.vox,t.added,t.removed,t.vox-t.baseVox,
                t.baseVox+t.added-t.removed == t.vox,t.bricks,t.sampleNs*ms,t.scanNs*ms,t.buildNs*ms,
                (t.sampleNs+t.buildNs)*ms,t.maxNs*1e-6));
        }
    }
}
