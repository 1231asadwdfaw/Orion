// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client;

import com.mojang.blaze3d.platform.NativeImage;
import net.minecraft.client.Minecraft;
import net.minecraft.client.model.geom.builders.UVPair;
import net.minecraft.client.renderer.block.dispatch.BlockStateModelPart;
import net.minecraft.client.renderer.texture.TextureAtlasSprite;
import net.minecraft.client.resources.model.geometry.BakedQuad;
import net.minecraft.core.Direction;
import net.minecraft.core.registries.BuiltInRegistries;
import net.minecraft.util.RandomSource;
import net.minecraft.world.level.block.state.BlockState;
import org.lwjgl.system.MemoryUtil;

import java.util.*;
import java.util.concurrent.ConcurrentHashMap;

/** One immutable sprite snapshot per atlas generation. Never dereference NativeImage on chunk workers. */
public final class ModLampShapes {
    private static volatile ModLampShapes active = new ModLampShapes();
    private final Map<TextureAtlasSprite, byte[]> tiles = new IdentityHashMap<>();
    private final Map<BlockState, Integer> poses = new ConcurrentHashMap<>();
    private static final int N = 16;
    private static final int MASK = 3, MARKED = 2, BRIGHT = 1;

    public void publish() { active = this; }

    public void capture(TextureAtlasSprite sprite, NativeImage diffuse, NativeImage spec,
                        int x0, int y0, int w, int h) {
        if (diffuse == null || diffuse.getPointer() == 0 || diffuse.format() != NativeImage.Format.RGBA) return;
        int width = Math.min(sprite.contents().width(), diffuse.getWidth());
        int height = Math.min(sprite.contents().height(), diffuse.getHeight());
        byte[] tile = new byte[N*N];
        for (int i = 0; i < N*N; i++) {
            int u = 2*(i%N)+1, v = 2*(i/N)+1;
            long p = diffuse.getPointer() + 4L*((long)(v*height/(2*N))*diffuse.getWidth()+u*width/(2*N));
            if ((MemoryUtil.memGetByte(p+3)&255) < 128) continue;
            // Raw LabPBR before Textures.cpp inverts alpha. Both 0 and 255 are non-emitting.
            if (spec != null) {
                long s = spec.getPointer() + 4L*((long)(y0+v*h/(2*N))*spec.getWidth()+x0+u*w/(2*N));
                int a = MemoryUtil.memGetByte(s+3)&255;
                if (a > 0 && a < 255) { tile[i] = MASK; continue; }
            }
            int r = MemoryUtil.memGetByte(p)&255, g = MemoryUtil.memGetByte(p+1)&255, b = MemoryUtil.memGetByte(p+2)&255;
            if (Math.max(r,Math.max(g,b)) >= 220 && r+g+b >= 400) tile[i] = BRIGHT;
        }
        tiles.put(sprite, tile);
    }

    public static int pose(BlockState state) {
        var atlas = active;
        return atlas.poses.computeIfAbsent(state, atlas::resolve);
    }

    private int resolve(BlockState state) {
        var id = BuiltInRegistries.BLOCK.getKey(state.getBlock());
        if (id == null || "minecraft".equals(id.getNamespace())) return 0;
        try {
            var model = Minecraft.getInstance().getModelManager().getBlockStateModelSet().get(state);
            List<BlockStateModelPart> parts = new ArrayList<>();
            model.collectParts(RandomSource.create(0L), parts);
            Bounds[] regions = {new Bounds(), new Bounds(), new Bounds(), new Bounds()};
            Bounds shade = new Bounds();
            for (var part : parts) {
                for (var q : part.getQuads(null)) collect(q, regions, shade);
                for (var dir : Direction.values())
                    for (var q : part.getQuads(dir)) collect(q, regions, shade);
            }
            Bounds selected = regions[0];
            for (int i = MASK; i > 0; --i) {
                if (regions[i].count >= (i == BRIGHT ? 8 : 1)) { selected = regions[i]; break; }
            }
            // Fabric/paper enclosures diffuse an inner bulb. Do not extend explicit material masks.
            if (regions[MASK].count == 0 && shade.count > 0 && shade.encloses(selected)) selected = shade;
            return selected.bestPose();
        } catch (RuntimeException unsupported) {
            System.err.println("[ModLamp] Using default geometry for " + state + ": " + unsupported);
            return 0;
        }
    }

    private void collect(BakedQuad q, Bounds[] regions, Bounds shade) {
        var sprite = q.materialInfo().sprite();
        String path = sprite.contents().name().getPath();
        boolean marked = q.materialInfo().lightEmission() > 0 || path.contains("bulb")
                || path.contains("lamp_on") || path.contains("emissive") || path.endsWith("glowstone");
        boolean diffuser = path.contains("shade") || path.contains("wool") || path.contains("paper");
        for (int i = 0; i < 4; i++) {
            var p = q.position(i);
            regions[0].add(p.x(),p.y(),p.z());
            if (marked) regions[MARKED].add(p.x(),p.y(),p.z());
            if (diffuser) shade.add(p.x(),p.y(),p.z());
        }
        byte[] tile = tiles.get(sprite);
        if (tile == null) return;
        for (int i = 0; i < N*N; i++) {
            float s = (i%N+0.5f)/N, t = (i/N+0.5f)/N;
            float x=0,y=0,z=0,u=0,v=0;
            for (int k = 0; k < 4; k++) {
                float weight = (k < 2 ? 1-s : s) * (k == 0 || k == 3 ? 1-t : t);
                var p = q.position(k);
                x += weight*p.x(); y += weight*p.y(); z += weight*p.z();
                u += weight*UVPair.unpackU(q.packedUV(k));
                v += weight*UVPair.unpackV(q.packedUV(k));
            }
            int col = Math.clamp((int)(N*(u-sprite.getU0())/(sprite.getU1()-sprite.getU0())),0,N-1);
            int row = Math.clamp((int)(N*(v-sprite.getV0())/(sprite.getV1()-sprite.getV0())),0,N-1);
            int signal = tile[row*N+col];
            if (signal != 0) regions[signal].add(x,y,z);
        }
    }

    // 1..15 only. 16..29 are glass guides. Keep in sync with mod_lamp.glsl.
    // Center and half extents, in model pixels.
    private static final int[][] BOXES = {
        {8,4,8,3,4,3},
        {8,8,8,3,3,3},
        {8,12,8,3,4,3},
        {8,5,8,6,5,6},
        {8,8,8,6,6,6},
        {8,11,8,6,5,6},
        {8,2,8,7,2,7},
        {8,14,8,7,2,7},
        {8,8,8,2,8,2},
        {8,8,8,6,8,6},
        {3,8,8,3,5,4},
        {13,8,8,3,5,4},
        {8,8,3,4,5,3},
        {8,8,13,4,5,3},
        {8,8,8,8,2,8},
    };

    private static final class Bounds {
        final float[] lo = {16,16,16}, hi = {0,0,0};
        int count;
        void add(float x,float y,float z) {
            include(0,x); include(1,y); include(2,z); count++;
        }
        void include(int axis,float value) {
            float p = Math.clamp(value*16,0,16);
            lo[axis] = Math.min(lo[axis],p);
            hi[axis] = Math.max(hi[axis],p);
        }
        boolean encloses(Bounds b) {
            for (int i=0;i<3;i++) if (lo[i] > b.lo[i] || hi[i] < b.hi[i]) return false;
            return true;
        }
        int bestPose() {
            if (count == 0 || (hi[0]-lo[0] >= 15 && hi[1]-lo[1] >= 15 && hi[2]-lo[2] >= 15)) return 0;
            float best = Float.POSITIVE_INFINITY;
            int pose = 0;
            for (int i=0;i<BOXES.length;i++) {
                int[] box = BOXES[i];
                float error = 0;
                for (int a=0;a<3;a++) {
                    float left = box[a]-box[a+3]-lo[a], right = hi[a]-box[a]-box[a+3];
                    error += left*left + right*right;
                }
                if (error < best) { best = error; pose = i+1; }
            }
            return pose;
        }
    }
}
