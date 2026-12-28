// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.ctm;

import java.util.Properties;

/** Parsed once per reload. Selection requires no neighbor lookups or mutable RNG. */
record TilePattern(int width, int height, String symmetry, int loops, long[] cumulative) {
    static TilePattern parse(Properties p, String method, int count) {
        if (!method.equals("random") && !method.equals("repeat")) return null;
        String symmetry = p.getProperty("symmetry","none").trim();
        if (!symmetry.equals("none") && !symmetry.equals("opposite") && !symmetry.equals("all"))
            throw new IllegalArgumentException("Invalid symmetry");
        if (method.equals("repeat")) {
            int width = Integer.parseInt(p.getProperty("width","0").trim());
            int height = Integer.parseInt(p.getProperty("height","0").trim());
            if (width <= 0 || height <= 0 || (long)width*height != count)
                throw new IllegalArgumentException("Repeat dimensions do not match tiles");
            return new TilePattern(width,height,symmetry,0,null);
        }
        int loops = Integer.parseInt(p.getProperty("randomLoops","0").trim());
        if (loops < 0 || loops > 9 || Boolean.parseBoolean(p.getProperty("linked","false").trim()))
            throw new IllegalArgumentException("Unsupported random options");
        String weights = p.getProperty("weights","").trim();
        if (weights.isEmpty()) return new TilePattern(0,0,symmetry,loops,null);
        String[] tokens = weights.split("\\s+");
        int supplied = Math.min(count,tokens.length);
        long[] sums = new long[count];
        long sum = 0;
        for (int i = 0; i < supplied; ++i) {
            int w = Integer.parseInt(tokens[i]);
            if (w < 0) throw new IllegalArgumentException("Negative random weight");
            sums[i] = sum += w;
        }
        if (sum == 0) throw new IllegalArgumentException("All random weights are zero");
        long mean = sum / supplied;
        for (int i = supplied; i < count; ++i) sums[i] = sum += mean;
        return new TilePattern(0,0,symmetry,loops,sums);
    }

    int random(int x, int y, int z, int face, int count) {
        int salt = switch (symmetry) {
            case "all" -> 0;
            case "opposite" -> face & ~1;
            default -> face;
        };
        long seed = ((long)x*0x9e3779b97f4a7c15L) ^ ((long)y*0xbf58476d1ce4e5b9L)
                ^ ((long)z*0x94d049bb133111ebL) ^ (salt*0xd6e8feb86659fd93L);
        for (int i = 0; i <= loops; ++i) {
            seed += 0x9e3779b97f4a7c15L;
            seed = (seed ^ (seed >>> 30))*0xbf58476d1ce4e5b9L;
            seed = (seed ^ (seed >>> 27))*0x94d049bb133111ebL;
            seed ^= seed >>> 31;
        }
        if (cumulative == null) return (int)((seed >>> 1) % count);
        long pick = (seed >>> 1) % cumulative[count-1];
        int lo = 0, hi = count-1;
        while (lo < hi) {
            int mid = (lo+hi) >>> 1;
            if (pick < cumulative[mid]) hi = mid;
            else lo = mid+1;
        }
        return lo;
    }

    int repeat(int u, int v) {
        return Math.floorMod(v,height)*width + Math.floorMod(u,width);
    }
}
