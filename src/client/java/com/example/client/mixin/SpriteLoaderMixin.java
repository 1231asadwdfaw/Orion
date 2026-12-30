// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.mixin;

import com.example.client.ItemEquipmentPbr;
import com.example.client.access.SpriteContentsExtension;
import com.mojang.blaze3d.platform.NativeImage;
import net.minecraft.client.Minecraft;
import net.minecraft.client.renderer.Sheets;
import net.minecraft.client.renderer.texture.SpriteContents;
import net.minecraft.client.renderer.texture.SpriteLoader;
import net.minecraft.client.renderer.texture.TextureAtlas;
import net.minecraft.client.resources.metadata.animation.FrameSize;
import net.minecraft.resources.Identifier;
import net.minecraft.server.packs.resources.Resource;
import net.minecraft.server.packs.resources.ResourceManager;
import org.lwjgl.system.MemoryUtil;
import org.spongepowered.asm.mixin.Final;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.Shadow;
import org.spongepowered.asm.mixin.Unique;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.ModifyVariable;

import java.io.InputStream;
import java.util.ArrayList;
import java.util.List;
import java.util.Optional;

@Mixin(SpriteLoader.class)
public class SpriteLoaderMixin {

    @Unique
    private static final boolean NON_BLOCK_ATLAS_SPRITE_CAP_OPT = true;

    @Unique
    private static final int NON_BLOCK_ATLAS_MAX_SPRITE_EDGE = 256;

    @Shadow
    @Final
    private Identifier location;

    @Unique
    private static boolean isThrottledNonBlockAtlas(Identifier loc) {
        return Sheets.SHIELD_SHEET.equals(loc)
                || Sheets.BANNER_SHEET.equals(loc)
                || Sheets.CHEST_SHEET.equals(loc)
                || Sheets.SHULKER_SHEET.equals(loc);
    }

    @Unique
    private static NativeImage boxDownscaleRgba(NativeImage src, int div) {
        final int srcW = src.getWidth();
        final int srcH = src.getHeight();
        final int dstW = srcW / div;
        final int dstH = srcH / div;
        final NativeImage dst = new NativeImage(NativeImage.Format.RGBA, dstW, dstH, false);
        final long srcPtr = src.getPointer();
        final long dstPtr = dst.getPointer();
        final long area = (long) div * (long) div;

        for (int dy = 0; dy < dstH; ++dy) {
            final int sy0 = dy * div;
            for (int dx = 0; dx < dstW; ++dx) {
                final int sx0 = dx * div;
                long sumR = 0L, sumG = 0L, sumB = 0L, sumA = 0L;
                for (int ky = 0; ky < div; ++ky) {
                    final long rowPtr = srcPtr + ((long) (sy0 + ky) * srcW + sx0) * 4L;
                    for (int kx = 0; kx < div; ++kx) {
                        final long p = rowPtr + (long) kx * 4L;
                        final int a = MemoryUtil.memGetByte(p + 3L) & 0xFF;
                        sumR += (long) (MemoryUtil.memGetByte(p) & 0xFF) * a;
                        sumG += (long) (MemoryUtil.memGetByte(p + 1L) & 0xFF) * a;
                        sumB += (long) (MemoryUtil.memGetByte(p + 2L) & 0xFF) * a;
                        sumA += a;
                    }
                }
                final int outA = (int) ((sumA + (area >> 1)) / area);
                final int outR = sumA == 0L ? 0 : (int) ((sumR + (sumA >> 1)) / sumA);
                final int outG = sumA == 0L ? 0 : (int) ((sumG + (sumA >> 1)) / sumA);
                final int outB = sumA == 0L ? 0 : (int) ((sumB + (sumA >> 1)) / sumA);
                final long dp = dstPtr + ((long) dy * dstW + dx) * 4L;
                MemoryUtil.memPutByte(dp, (byte) outR);
                MemoryUtil.memPutByte(dp + 1L, (byte) outG);
                MemoryUtil.memPutByte(dp + 2L, (byte) outB);
                MemoryUtil.memPutByte(dp + 3L, (byte) outA);
            }
        }
        return dst;
    }

    @ModifyVariable(method = "stitch", at = @At("HEAD"), argsOnly = true, ordinal = 0)
    private List<SpriteContents> prepareAtlasSprites(List<SpriteContents> sprites) {
        // Resizing closes the old SpriteContents, including its companion images.
        List<SpriteContents> prepared = throttleNonBlockAtlasSprites(sprites);
        if (prepared != null && (TextureAtlas.LOCATION_BLOCKS.equals(location)
                || ItemEquipmentPbr.supports(location))) {
            loadPbrSprites(prepared);
            if (TextureAtlas.LOCATION_BLOCKS.equals(location)) {
                prepared = com.example.client.ctm.CtmLoader.prepare(Minecraft.getInstance().getResourceManager(), prepared);
            }
        }
        return prepared;
    }

    @Unique
    private List<SpriteContents> throttleNonBlockAtlasSprites(List<SpriteContents> sprites) {
        if (!NON_BLOCK_ATLAS_SPRITE_CAP_OPT || sprites == null || sprites.isEmpty() || !isThrottledNonBlockAtlas(this.location)) {
            return sprites;
        }

        List<SpriteContents> updated = null;
        int downscaledCount = 0;

        for (int i = 0; i < sprites.size(); ++i) {
            final SpriteContents sprite = sprites.get(i);
            if (sprite == null || sprite.isAnimated()) {
                if (updated != null) {
                    updated.add(sprite);
                }
                continue;
            }

            final int w = sprite.width();
            final int h = sprite.height();
            final int maxEdge = Math.max(w, h);
            if (maxEdge <= NON_BLOCK_ATLAS_MAX_SPRITE_EDGE) {
                if (updated != null) {
                    updated.add(sprite);
                }
                continue;
            }

            final NativeImage orig = ((SpriteContentsAccessor) (Object) sprite).orion$getOriginalImage();
            if (orig == null || orig.format() != NativeImage.Format.RGBA || orig.getWidth() != w || orig.getHeight() != h) {
                if (updated != null) {
                    updated.add(sprite);
                }
                continue;
            }

            int div = 1;
            while ((maxEdge / div) > NON_BLOCK_ATLAS_MAX_SPRITE_EDGE
                    && (w % (div << 1)) == 0
                    && (h % (div << 1)) == 0) {
                div <<= 1;
            }
            if (div <= 1) {
                if (updated != null) {
                    updated.add(sprite);
                }
                continue;
            }

            final NativeImage resized = boxDownscaleRgba(orig, div);
            final SpriteContents replacement = new SpriteContents(
                    sprite.name(),
                    new FrameSize(w / div, h / div),
                    resized
            );
            sprite.close();

            if (updated == null) {
                updated = new ArrayList<>(sprites.size());
                for (int j = 0; j < i; ++j) {
                    updated.add(sprites.get(j));
                }
            }
            updated.add(replacement);
            ++downscaledCount;
        }

        if (downscaledCount > 0) {
            System.out.println(
                    "[ATLAS THROTTLE] atlas=" + this.location
                            + " downscaled=" + downscaledCount + "/" + sprites.size()
                            + " maxEdge=" + NON_BLOCK_ATLAS_MAX_SPRITE_EDGE
            );
            return updated;
        }
        return sprites;
    }

    @Unique
    private void loadPbrSprites(List<SpriteContents> sprites) {
        ResourceManager manager = Minecraft.getInstance().getResourceManager();
        for (SpriteContents sprite : sprites) {
            if (sprite == null) continue;
            Identifier id = sprite.name();
            // In 26.3 the paintings directory has an empty sprite prefix.
            String path = Sheets.PAINTINGS_SHEET.equals(location) ? "painting/" + id.getPath() : id.getPath();
            String normalPath = "textures/" + path + "_n.png";
            String specularPath = "textures/" + path + "_s.png";

            Identifier normalId = Identifier.fromNamespaceAndPath(id.getNamespace(), normalPath);
            Identifier specularId = Identifier.fromNamespaceAndPath(id.getNamespace(), specularPath);
            Optional<Resource> normalResource = manager.getResource(normalId);
            if (normalResource.isPresent()) {
                try (InputStream is = normalResource.get().open()) {
                    NativeImage img = NativeImage.read(is);
                    ((SpriteContentsExtension) sprite).fabric_setNormalImage(img);
                } catch (Exception e) {
                }
            }

            Optional<Resource> specularResource = manager.getResource(specularId);
            if (specularResource.isPresent()) {
                try (InputStream is = specularResource.get().open()) {
                    NativeImage img = NativeImage.read(is);
                    ((SpriteContentsExtension) sprite).fabric_setSpecularImage(img);
                } catch (Exception e) {
                }
            }
        }
    }
}