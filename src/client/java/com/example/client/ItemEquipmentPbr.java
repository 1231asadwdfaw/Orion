// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client;

import com.example.client.access.SpriteContentsExtension;
import com.example.client.mixin.SpriteContentsAccessor;
import com.mojang.blaze3d.platform.NativeImage;
import net.minecraft.client.Minecraft;
import net.minecraft.client.renderer.Sheets;
import net.minecraft.client.renderer.texture.TextureAtlas;
import net.minecraft.client.renderer.texture.DynamicTexture;
import net.minecraft.client.renderer.texture.SpriteLoader;
import net.minecraft.resources.Identifier;

import java.util.HashMap;
import java.util.Map;

/** Companion maps for 26.3 atlases sampled through entity texture slots. */
public final class ItemEquipmentPbr {
    private static final int MAX_EDGE = 2048;
    private static final Map<Identifier, Identifier[]> MAPS = new HashMap<>();

    private ItemEquipmentPbr() {}

    public static boolean supports(Identifier atlas) {
        return TextureAtlas.LOCATION_ITEMS.equals(atlas) || Sheets.CHEST_SHEET.equals(atlas)
                || Sheets.SHULKER_SHEET.equals(atlas) || Sheets.DECORATED_POT_SHEET.equals(atlas)
                || Sheets.BANNER_SHEET.equals(atlas) || Sheets.SHIELD_SHEET.equals(atlas)
                || Sheets.PAINTINGS_SHEET.equals(atlas);
    }

    static Identifier[] maps(Identifier atlas) {
        return MAPS.get(atlas);
    }

    // Preserve the original procedural fallback only for equipment without a specular map.
    private static boolean useFallback(String name) {
        return name.startsWith("item/") && (name.contains("_sword") || name.contains("_helmet")
                || name.contains("_chestplate") || name.contains("_leggings") || name.contains("_boots"));
    }

    public static void upload(Identifier location, SpriteLoader.Preparations atlas) {
        EntityRtCapture.invalidateAtlasTextures();
        boolean items = TextureAtlas.LOCATION_ITEMS.equals(location);
        var manager = Minecraft.getInstance().getTextureManager();
        AtlasPbrAnimation.reset(location);
        var animations = new AtlasPbrAnimation();
        Identifier[] previous = MAPS.remove(location);
        if (previous != null) {
            for (Identifier id : previous) if (id != null) manager.release(id);
        }
        int srcW = atlas.width(), srcH = atlas.height();
        int scale = 1;
        while (Math.max(srcW / scale, srcH / scale) > MAX_EDGE) scale <<= 1;
        int w = Math.max(1, srcW / scale), h = Math.max(1, srcH / scale);
        int mapped = 0, fallbackCount = 0;
        DynamicTexture normals = null, specs = null;
        try {
            for (var entry : atlas.regions().entrySet()) {
                String name = entry.getKey().getPath();
                var sprite = entry.getValue();
                var contents = sprite.contents();
                var ext = (SpriteContentsExtension) contents;
                NativeImage normal = ext.fabric_getNormalImage();
                NativeImage spec = ext.fabric_getSpecularImage();
                boolean synthetic = spec == null && items && useFallback(name)
                        && !name.endsWith("_n") && !name.endsWith("_s");
                if (normal == null && spec == null && !synthetic) continue;
                if (normal != null || spec != null) ++mapped;
                if (synthetic) ++fallbackCount;

                // Allocate only channels in use. Zero RGB marks missing regions in the entity shader.
                if (normal != null && normals == null) normals = new DynamicTexture("Orion normals " + location, w, h, true);
                if ((spec != null || synthetic) && specs == null) specs = new DynamicTexture("Orion specular " + location, w, h, true);
                NativeImage normalAtlas = normal == null ? null : normals.getPixels();
                NativeImage specAtlas = spec == null && !synthetic ? null : specs.getPixels();
                NativeImage diffuse = synthetic ? ((SpriteContentsAccessor) contents).orion$getOriginalImage() : null;
                int dstX = Math.max(0, Math.min(w - 1, Math.round(sprite.getU0() * w)));
                int dstY = Math.max(0, Math.min(h - 1, Math.round(sprite.getV0() * h)));
                int width = Math.max(1, Math.min(w - dstX, Math.round((sprite.getU1() - sprite.getU0()) * w)));
                int height = Math.max(1, Math.min(h - dstY, Math.round((sprite.getV1() - sprite.getV0()) * h)));
                for (int y = 0; y < height; ++y) {
                    for (int x = 0; x < width; ++x) {
                        int u = dstX + x, v = dstY + y;
                        if (normal != null) {
                            normalAtlas.setPixel(u, v, sample(normal, x, y, width, height));
                        }
                        if (specAtlas == null) continue;
                        int s = spec == null ? fallback(name, sample(diffuse, x, y, width, height))
                                : sample(spec, x, y, width, height);
                        // Transparent padding can carry zero alpha. LabPBR uses 255 for no emission.
                        specAtlas.setPixel(u, v, (s >>> 24) == 0 ? s | 0xff000000 : s);
                    }
                }
                animations.add(location,entry.getKey(),sprite.isAnimated(),false,normal,normals,dstX,dstY,width,height);
                animations.add(location,entry.getKey(),sprite.isAnimated(),true,spec,specs,dstX,dstY,width,height);
            }
            String base = "pbr/" + location.getNamespace() + "/" + location.getPath();
            Identifier[] ids = new Identifier[2];
            if (normals != null) {
                normals.upload();
                ids[0] = Identifier.fromNamespaceAndPath("orion", base + "_n");
                manager.register(ids[0], normals);
                normals = null;
            }
            if (specs != null) {
                specs.upload();
                ids[1] = Identifier.fromNamespaceAndPath("orion", base + "_s");
                manager.register(ids[1], specs);
                specs = null;
            }
            // An empty pair is a completed lookup, distinct from an atlas still loading.
            MAPS.put(location, ids);
            animations.publish(location);
            System.out.println("[RTX-PBR] atlas=" + location + " mapped=" + mapped
                    + " fallback=" + fallbackCount + " size=" + w + "x" + h);
        } finally {
            if (normals != null) normals.close();
            if (specs != null) specs.close();
            for (var sprite : atlas.regions().values()) {
                ((SpriteContentsExtension) sprite.contents()).fabric_releasePbrImages();
            }
        }
    }

    private static int sample(NativeImage image, int x, int y, int w, int h) {
        int sw = image.getWidth(), sh = image.getHeight();
        // Use the first frame for vertical animation strips.
        int frame = Math.max(1, sw * h / w);
        if (sh > frame && sh % frame == 0) sh = frame;
        return image.getPixel((2 * x + 1) * sw / (2 * w), (2 * y + 1) * sh / (2 * h));
    }

    private static int fallback(String name, int color) {
        int r = color >> 16 & 255, g = color >> 8 & 255, b = color & 255;
        // Keep brown grips dielectric when a pack omits the specular map.
        if (name.contains("_sword") && r > g && g > b && b * 2 < r && g < 132) return 0xff410a00;
        if (name.contains("iron_") || name.contains("chainmail_")) return 0xff81e600;
        if (name.contains("golden_")) return 0xffa0e700;
        if (name.contains("diamond_")) return 0xffae2c00;
        if (name.contains("netherite_")) return 0xff75ff00;
        if (name.contains("copper_")) return 0xff8cea00;
        return 0xff410a00;
    }
}
