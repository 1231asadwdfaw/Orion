// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client;

import com.mojang.blaze3d.platform.NativeImage;
import com.mojang.blaze3d.systems.RenderSystem;
import com.mojang.renderpearl.api.commands.CommandEncoder;
import net.minecraft.client.Minecraft;
import net.minecraft.client.renderer.Sheets;
import net.minecraft.client.renderer.texture.DynamicTexture;
import net.minecraft.client.resources.metadata.animation.AnimationMetadataSection;
import net.minecraft.resources.Identifier;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/** Render-thread only. Companions on vanilla RGBA atlases, never the native BC7 block atlas. */
public final class AtlasPbrAnimation {
    private static final Map<Identifier,AtlasPbrAnimation> ACTIVE = new HashMap<>();
    private static final int MAX_BYTES = 16 << 20;
    private final List<Track> tracks = new ArrayList<>();
    private int bytes;

    static void reset(Identifier atlas) {
        ACTIVE.remove(atlas);
    }

    void publish(Identifier atlas) {
        if (!tracks.isEmpty()) ACTIVE.put(atlas,this);
    }

    public static void tick(Identifier atlas) {
        var animations = ACTIVE.get(atlas);
        if (animations == null) return;
        CommandEncoder encoder = null;
        for (int i = 0; i < animations.tracks.size(); i++) {
            Track t = animations.tracks.get(i);
            if (--t.remaining > 0) continue;
            int old = t.order[t.step];
            t.step = (t.step + 1) % t.order.length;
            t.remaining = t.durations[t.step];
            int frame = t.order[t.step];
            if (frame == old) continue;
            if (encoder == null) encoder = RenderSystem.getDevice().createCommandEncoder();
            encoder.writeToTexture(t.target.getTexture(),t.frames[frame].rewind(),0,0,t.x,t.y,t.w,t.h);
        }
    }

    private static final class Track {
        final DynamicTexture target;
        final int x,y,w,h;
        final ByteBuffer[] frames;
        final int[] order,durations;
        int step,remaining;

        Track(DynamicTexture target, int x, int y, int w, int h, ByteBuffer[] frames, int[] order, int[] durations) {
            this.target = target;
            this.x = x;
            this.y = y;
            this.w = w;
            this.h = h;
            this.frames = frames;
            this.order = order;
            this.durations = durations;
            remaining = durations[0];
        }
    }

    private static AnimationMetadataSection metadata(Identifier sprite, String path) throws IOException {
        var id = Identifier.fromNamespaceAndPath(sprite.getNamespace(),"textures/" + path + ".png");
        var resource = Minecraft.getInstance().getResourceManager().getResource(id);
        return resource.isEmpty() ? null : resource.get().metadata().getSection(AnimationMetadataSection.TYPE).orElse(null);
    }

    void add(Identifier atlas, Identifier sprite, boolean animatedBase, boolean specular, NativeImage src,
             DynamicTexture target, int x, int y, int w, int h) {
        if (src == null) return;
        String path = (Sheets.PAINTINGS_SHEET.equals(atlas) ? "painting/" : "") + sprite.getPath();
        AnimationMetadataSection meta;
        try {
            meta = metadata(sprite,path + (specular ? "_s" : "_n"));
            if (meta == null && animatedBase) meta = metadata(sprite,path);
        } catch (IOException | IllegalArgumentException invalid) {
            return;
        }
        if (meta == null) return;
        var size = meta.calculateFrameSize(src.getWidth(),src.getHeight());
        int fw = size.width(), fh = size.height();
        if (fw <= 0 || fh <= 0 || src.getWidth()%fw != 0 || src.getHeight()%fh != 0) return;
        int columns = src.getWidth()/fw, count = columns*(src.getHeight()/fh);
        if (count < 2 || count > 4096 || 4L*w*h*count > MAX_BYTES-bytes) return;
        var explicit = meta.frames().orElse(List.of());
        int steps = explicit.isEmpty() ? count : explicit.size();
        int[] order = new int[steps], durations = new int[steps];
        for (int i = 0; i < steps; ++i) {
            order[i] = explicit.isEmpty() ? i : explicit.get(i).index();
            durations[i] = explicit.isEmpty() ? meta.defaultFrameTime() : explicit.get(i).time().orElse(meta.defaultFrameTime());
            if (order[i] < 0 || order[i] >= count || durations[i] <= 0) return;
        }
        // Resample once at reload. The native upload consumes tightly packed RGBA bytes.
        ByteBuffer[] frames = new ByteBuffer[count];
        for (int frame : order) {
            if (frames[frame] != null) continue;
            int ox = frame%columns*fw, oy = frame/columns*fh;
            ByteBuffer data = ByteBuffer.allocateDirect(4*w*h);
            bytes += data.capacity();
            for (int v = 0; v < h; ++v) {
                for (int u = 0; u < w; ++u) {
                    int c = src.getPixel(ox+(2*u+1)*fw/(2*w),oy+(2*v+1)*fh/(2*h));
                    if (specular && (c >>> 24) == 0) c |= 0xff000000;
                    if (frame == order[0]) target.getPixels().setPixel(x+u,y+v,c);
                    data.put((byte)(c >> 16)).put((byte)(c >> 8)).put((byte)c).put((byte)(c >> 24));
                }
            }
            frames[frame] = data.flip();
        }
        if (steps > 1) tracks.add(new Track(target,x,y,w,h,frames,order,durations));
    }
}
