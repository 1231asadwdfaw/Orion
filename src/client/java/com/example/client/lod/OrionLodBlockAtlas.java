// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.lod;

import com.example.client.mixin.SpriteContentsAccessor;
import com.example.vulkan.NativeVulkan;
import com.mojang.blaze3d.platform.NativeImage;
import net.minecraft.client.renderer.texture.TextureAtlasSprite;
import org.lwjgl.system.MemoryUtil;

import java.util.Arrays;
import java.util.HashMap;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;

/**
 * 为内置 3D 体素光追 LOD 构建 1024×1024（64×64 个 16×16 砖块、5 级 Mipmap）的纹理图集。
 * 直接从当前激活资源包的方块图集（TextureAtlasPBRMixin）采样 frame 0 并生成逐砖块独立 Mip 链，
 * 通过既有 NativeVulkan.uploadVoxyLodAtlas 上传至 Vulkan 绑定 45，实现远景真纹理与平滑 Mip 退化。
 */
public final class OrionLodBlockAtlas {

    public static final int ATLAS_SIZE = 1024;
    public static final int TILE_PIXELS = 16;
    public static final int GRID_TILES = 64;
    public static final int MAX_TILES = GRID_TILES * GRID_TILES - 1; // 4095 reserved as NO_TILE sentinel
    public static final int MIP_LEVELS = 5;
    public static final int NO_TILE = -1;

    public static final int MAT_OPAQUE = 0;
    public static final int MAT_LEAVES = 1;
    public static final int MAT_LAVA = 6;
    public static final int MAT_WATER = 12;
    public static final int MAT_AIR = 14;
    public static final int MAT_EMISSIVE = 15;

    public static final int TINT_NONE = 0;
    public static final int TINT_GRASS = 1;
    public static final int TINT_FOLIAGE = 2;
    public static final int TINT_WATER = 3;
    public static final int TINT_SPRUCE = 4;
    public static final int TINT_BIRCH = 5;
    public static final int TINT_CHERRY = 6;

    public record BlockVisual(
            int topTile,
            int bottomTile,
            int sideTile,
            int materialByte,
            int tintMode,
            boolean topTintOnly,
            int alphaByte,
            boolean transparentPass,
            boolean occluder,
            int fallbackRgb,
            int lightColorFamily
    ) {
        public BlockVisual(
                int topTile, int bottomTile, int sideTile,
                int materialByte, int tintMode, boolean topTintOnly,
                int alphaByte, boolean transparentPass, boolean occluder, int fallbackRgb
        ) {
            this(topTile, bottomTile, sideTile, materialByte, tintMode, topTintOnly,
                    alphaByte, transparentPass, occluder, fallbackRgb, -1);
        }

        public static final BlockVisual AIR = new BlockVisual(
                NO_TILE, NO_TILE, NO_TILE, MAT_AIR, TINT_NONE, false, 0, false, false, 0, -1
        );

        public int tileForFace(int faceDir) {
            // 0:+Y, 1:-Y, 2:+X, 3:-X, 4:+Z, 5:-Z
            if (faceDir == 0) return topTile;
            if (faceDir == 1) return bottomTile;
            return sideTile;
        }
    }

    private static volatile byte[] atlasBytes = null;
    private static volatile int[] tileAvgRgb = null;
    private static volatile Map<String, Integer> spriteTiles = Map.of();
    private static volatile int atlasGeneration = 0;
    private static volatile long atlasLayoutHash = 0L;
    private static int uploadedGeneration = -1;
    private static int uploadCheckTicks = 0;

    private static final ConcurrentHashMap<String, BlockVisual> VISUAL_CACHE = new ConcurrentHashMap<>(512);

    private OrionLodBlockAtlas() {
    }

    public static void onBlockAtlasStitched(Map<?, TextureAtlasSprite> regions) {
        if (regions == null || regions.isEmpty()) {
            return;
        }

        final int[] mipOffsets = new int[MIP_LEVELS];
        int totalBytes = 0;
        for (int mip = 0; mip < MIP_LEVELS; mip++) {
            mipOffsets[mip] = totalBytes;
            int extent = ATLAS_SIZE >> mip;
            totalBytes += extent * extent * 4;
        }

        final byte[] buf = new byte[totalBytes];
        final Map<String, Integer> tileMap = new HashMap<>(regions.size() * 2);

        record AtlasEntry(String fullKey, String path, NativeImage img, int group) {}
        final java.util.List<AtlasEntry> entries = new java.util.ArrayList<>(regions.size());
        NativeImage grassSideOverlayImg = null;

        for (Map.Entry<?, TextureAtlasSprite> entry : regions.entrySet()) {
            final String fullKey = entry.getKey().toString();
            final TextureAtlasSprite sprite = entry.getValue();
            if (sprite == null || sprite.contents() == null) {
                continue;
            }
            final NativeImage img = ((SpriteContentsAccessor) (Object) sprite.contents()).orion$getOriginalImage();
            if (img == null || img.getWidth() <= 0 || img.getHeight() <= 0 || img.getPointer() == 0L) {
                continue;
            }
            final int colon = fullKey.indexOf(':');
            final String path = colon >= 0 ? fullKey.substring(colon + 1) : fullKey;

            if ("block/grass_block_side_overlay".equals(path)) {
                grassSideOverlayImg = img;
            }
            if (path.contains("missingno") || path.endsWith("/missing")
                    || path.endsWith("_n") || path.endsWith("_s") || path.endsWith("_e")
                    || path.endsWith("_normal") || path.endsWith("_specular")) {
                continue;
            }
            final boolean isVanilla = colon < 0 || "minecraft".equals(fullKey.substring(0, colon));
            final int group = path.startsWith("block/") ? (isVanilla ? 0 : 1) : 2;
            entries.add(new AtlasEntry(fullKey, path, img, group));
        }

        entries.sort((a, b) -> {
            int gc = Integer.compare(a.group(), b.group());
            return gc != 0 ? gc : a.fullKey().compareTo(b.fullKey());
        });

        long layoutHash = 0xCBF29CE484222325L;
        final int[] avgRgbOut = new int[MAX_TILES + 1];
        Arrays.fill(avgRgbOut, -1);
        final int mip4Off = mipOffsets[MIP_LEVELS - 1];
        int nextTile = 0;
        for (AtlasEntry ae : entries) {
            if (nextTile >= MAX_TILES) {
                break;
            }
            final int tileId = nextTile++;
            final int tx = (tileId % GRID_TILES) * TILE_PIXELS;
            final int ty = (tileId / GRID_TILES) * TILE_PIXELS;

            final NativeImage overlay = "block/grass_block_side".equals(ae.path()) ? grassSideOverlayImg : null;
            writeTileMip0(ae.img(), overlay, buf, mipOffsets[0], tx, ty);
            generateTileMipChain(buf, mipOffsets, tileId);
            final int m4Idx = mip4Off + ((tileId / GRID_TILES) * GRID_TILES + (tileId % GRID_TILES)) * 4;
            avgRgbOut[tileId] = ((buf[m4Idx] & 0xFF) << 16)
                    | ((buf[m4Idx + 1] & 0xFF) << 8)
                    | (buf[m4Idx + 2] & 0xFF);

            final String fullKey = ae.fullKey();
            final String path = ae.path();
            tileMap.put(fullKey, tileId);
            tileMap.putIfAbsent(path, tileId);
            if (path.startsWith("block/")) {
                tileMap.putIfAbsent(path.substring("block/".length()), tileId);
            }

            layoutHash ^= (tileId * 0x9E3779B97F4A7C15L);
            layoutHash *= 0x100000001B3L;
            for (int i = 0; i < fullKey.length(); i++) {
                layoutHash ^= fullKey.charAt(i);
                layoutHash *= 0x100000001B3L;
            }
        }

        atlasBytes = buf;
        tileAvgRgb = avgRgbOut;
        spriteTiles = Map.copyOf(tileMap);
        VISUAL_CACHE.clear();
        atlasLayoutHash = layoutHash;
        atlasGeneration++;
    }

    public static long getLayoutHash() {
        return atlasLayoutHash;
    }

    public static int getAtlasGeneration() {
        return atlasGeneration;
    }

    public static boolean isReady() {
        return atlasBytes != null && !spriteTiles.isEmpty();
    }

    public static int getTileAvgRgb(int tileId) {
        final int[] arr = tileAvgRgb;
        if (arr == null || tileId < 0 || tileId >= arr.length) {
            return -1;
        }
        return arr[tileId];
    }

    public static boolean ensureUploadedToNative() {
        final byte[] bytes = atlasBytes;
        final int gen = atlasGeneration;
        if (bytes == null || bytes.length == 0) {
            return false;
        }
        uploadCheckTicks++;
        if (uploadedGeneration == gen && (uploadCheckTicks % 600) != 0) {
            return true;
        }
        if (NativeVulkan.uploadVoxyLodAtlas(bytes, ATLAS_SIZE, MIP_LEVELS)) {
            uploadedGeneration = gen;
            return true;
        }
        return false;
    }

    public static void invalidateUploadedFlag() {
        uploadedGeneration = -1;
    }

    public static int lightColorFamilyForBlock(String blockName, boolean unlitOverride) {
        if (blockName == null || blockName.isEmpty()) {
            return -1;
        }
        final int colon = blockName.indexOf(':');
        final String shortName = colon >= 0 ? blockName.substring(colon + 1) : blockName;

        if ("redstone_lamp".equals(shortName) || "copper_bulb".equals(shortName)
                || "campfire".equals(shortName) || "soul_campfire".equals(shortName)
                || "furnace".equals(shortName) || "blast_furnace".equals(shortName)
                || "smoker".equals(shortName)) {
            if (unlitOverride) {
                return -1;
            }
        }

        // 2: Crisp White (6200K)
        if ("sea_lantern".equals(shortName) || "beacon".equals(shortName) || "end_rod".equals(shortName)) {
            return 2;
        }
        // 3: Soul Cyan-Blue
        if ("soul_lantern".equals(shortName) || "soul_torch".equals(shortName)
                || "soul_wall_torch".equals(shortName) || "soul_campfire".equals(shortName)
                || "soul_fire".equals(shortName) || "conduit".equals(shortName)) {
            return 3;
        }
        // 4: Deep Red-Orange
        if ("redstone_lamp".equals(shortName) || "redstone_torch".equals(shortName)
                || "redstone_wall_torch".equals(shortName) || "lava".equals(shortName)
                || "magma_block".equals(shortName)) {
            return 4;
        }
        // 5: Purple
        if ("nether_portal".equals(shortName) || "crying_obsidian".equals(shortName)
                || "respawn_anchor".equals(shortName) || "pearlescent_froglight".equals(shortName)
                || "enchanting_table".equals(shortName) || shortName.contains("amethyst")) {
            return 5;
        }
        // 6: Mint Green
        if ("verdant_froglight".equals(shortName) || "glow_lichen".equals(shortName)
                || "sea_pickle".equals(shortName) || "cave_vines".equals(shortName)
                || "cave_vines_plant".equals(shortName)) {
            return 6;
        }
        // 1: Warm White
        if ("glowstone".equals(shortName) || "shroomlight".equals(shortName)
                || "ochre_froglight".equals(shortName) || "copper_bulb".equals(shortName)) {
            return 1;
        }
        // 0: Warm Candle / Torch / Lantern
        if ("torch".equals(shortName) || "wall_torch".equals(shortName)
                || "lantern".equals(shortName) || "campfire".equals(shortName)
                || "fire".equals(shortName) || "jack_o_lantern".equals(shortName)
                || "furnace".equals(shortName) || "blast_furnace".equals(shortName)
                || "smoker".equals(shortName) || "candle".equals(shortName)
                || shortName.endsWith("_candle") || shortName.endsWith("_candle_cake")) {
            return 0;
        }
        return -1;
    }

    public static BlockVisual resolve(String blockName) {
        return resolve(blockName, false);
    }

    public static BlockVisual resolve(String blockName, boolean unlitOverride) {
        if (blockName == null || blockName.isEmpty()) {
            return BlockVisual.AIR;
        }
        final String cacheKey = unlitOverride ? (blockName + "#unlit") : blockName;
        BlockVisual cached = VISUAL_CACHE.get(cacheKey);
        if (cached != null) {
            return cached;
        }
        BlockVisual computed = computeVisual(blockName, unlitOverride);
        if (VISUAL_CACHE.size() < 4096) {
            VISUAL_CACHE.putIfAbsent(cacheKey, computed);
        }
        return computed;
    }

    private static BlockVisual computeVisual(String fullName, boolean unlitOverride) {
        final int colon = fullName.indexOf(':');
        final String shortName = colon >= 0 ? fullName.substring(colon + 1) : fullName;

        if ("air".equals(shortName) || "cave_air".equals(shortName) || "void_air".equals(shortName)
                || "barrier".equals(shortName) || "light".equals(shortName) || "structure_void".equals(shortName)) {
            return BlockVisual.AIR;
        }
        // 非完整矮植物/花草/火把/珊瑚/农作物在远景体素中跳过，避免放大成实心大块或杂色点
        if ("short_grass".equals(shortName) || "tall_grass".equals(shortName) || "fern".equals(shortName)
                || "large_fern".equals(shortName) || "dead_bush".equals(shortName)
                || "short_dry_grass".equals(shortName) || "tall_dry_grass".equals(shortName)
                || "bush".equals(shortName) || "firefly_bush".equals(shortName)
                || "wildflowers".equals(shortName) || "leaf_litter".equals(shortName)
                || "pink_petals".equals(shortName) || "cactus_flower".equals(shortName)
                || "dandelion".equals(shortName) || "poppy".equals(shortName)
                || "cornflower".equals(shortName) || "oxeye_daisy".equals(shortName)
                || "azure_bluet".equals(shortName) || "allium".equals(shortName)
                || "blue_orchid".equals(shortName) || "lily_of_the_valley".equals(shortName)
                || "sunflower".equals(shortName) || "lilac".equals(shortName)
                || "rose_bush".equals(shortName) || "peony".equals(shortName)
                || "wither_rose".equals(shortName) || "torchflower".equals(shortName)
                || "pitcher_plant".equals(shortName) || "open_eyeblossom".equals(shortName)
                || "closed_eyeblossom".equals(shortName)
                || "sweet_berry_bush".equals(shortName) || "sugar_cane".equals(shortName)
                || "bamboo".equals(shortName) || "bamboo_sapling".equals(shortName)
                || "brown_mushroom".equals(shortName) || "red_mushroom".equals(shortName)
                || "crimson_fungus".equals(shortName) || "warped_fungus".equals(shortName)
                || "crimson_roots".equals(shortName) || "warped_roots".equals(shortName)
                || "nether_sprouts".equals(shortName) || "twisting_vines".equals(shortName)
                || "weeping_vines".equals(shortName) || "cave_vines".equals(shortName)
                || "cave_vines_plant".equals(shortName) || "glow_lichen".equals(shortName)
                || "hanging_roots".equals(shortName) || "moss_carpet".equals(shortName)
                || "pale_moss_carpet".equals(shortName) || "pale_hanging_moss".equals(shortName)
                || "small_dripleaf".equals(shortName) || "big_dripleaf".equals(shortName)
                || "big_dripleaf_stem".equals(shortName) || "spore_blossom".equals(shortName)
                || "seagrass".equals(shortName) || "tall_seagrass".equals(shortName)
                || "kelp".equals(shortName) || "kelp_plant".equals(shortName)
                || "sea_pickle".equals(shortName) || "cobweb".equals(shortName)
                || "lever".equals(shortName) || "redstone_wire".equals(shortName)
                || "repeater".equals(shortName) || "comparator".equals(shortName)
                || "tripwire".equals(shortName) || "tripwire_hook".equals(shortName)
                || "string".equals(shortName) || "ladder".equals(shortName)
                || "scaffolding".equals(shortName) || "flower_pot".equals(shortName)
                || "wheat".equals(shortName) || "carrots".equals(shortName)
                || "potatoes".equals(shortName) || "beetroots".equals(shortName)
                || "melon_stem".equals(shortName) || "pumpkin_stem".equals(shortName)
                || "nether_wart".equals(shortName) || "cocoa".equals(shortName)
                || "frogspawn".equals(shortName) || "turtle_egg".equals(shortName)
                || "sniffer_egg".equals(shortName)
                || "torch".equals(shortName) || "wall_torch".equals(shortName)
                || "soul_torch".equals(shortName) || "soul_wall_torch".equals(shortName)
                || "redstone_torch".equals(shortName) || "redstone_wall_torch".equals(shortName)
                || "snow".equals(shortName) || "vine".equals(shortName) || "lily_pad".equals(shortName)
                || shortName.startsWith("potted_") || shortName.startsWith("attached_")
                || shortName.endsWith("_carpet") || shortName.endsWith("_sapling")
                || shortName.endsWith("_tulip") || shortName.endsWith("_button")
                || shortName.endsWith("_pressure_plate") || shortName.contains("rail")
                || shortName.endsWith("_sign") || shortName.endsWith("_hanging_sign")
                || shortName.endsWith("_banner") || shortName.endsWith("_coral")
                || shortName.endsWith("_coral_fan") || shortName.endsWith("_wall_coral_fan")) {
            return BlockVisual.AIR;
        }

        if ("water".equals(shortName) || "bubble_column".equals(shortName)) {
            int t = findTile("water_still");
            return new BlockVisual(t, t, t, MAT_WATER, TINT_WATER, false, 185, true, false, 0x3F76E4);
        }
        if ("lava".equals(shortName)) {
            int t = findTile("lava_still");
            return new BlockVisual(t, t, t, MAT_LAVA, TINT_NONE, false, 255, false, true, 0xEA6416, 4);
        }

        if ("grass_block".equals(shortName)) {
            int top = findTile("grass_block_top");
            int bot = findTile("dirt");
            int side = findTile("grass_block_side");
            return new BlockVisual(top, bot, side, MAT_OPAQUE, TINT_GRASS, true, 255, false, true, 0x72B44E);
        }

        if (shortName.endsWith("_leaves")) {
            int t = findTile(shortName);
            int tint = TINT_FOLIAGE;
            if (shortName.contains("spruce")) tint = TINT_SPRUCE;
            else if (shortName.contains("birch")) tint = TINT_BIRCH;
            else if (shortName.contains("cherry") || shortName.contains("azalea") || shortName.contains("pale_oak")) {
                tint = TINT_NONE;
            }
            return new BlockVisual(t, t, t, MAT_LEAVES, tint, false, 255, true, false, 0x58A632);
        }

        if ("ice".equals(shortName) || "frosted_ice".equals(shortName)) {
            int t = findTile("ice");
            return new BlockVisual(t, t, t, MAT_OPAQUE, TINT_NONE, false, 175, true, false, 0x92BFF5);
        }
        if ("glass".equals(shortName) || "tinted_glass".equals(shortName) || shortName.endsWith("_stained_glass")
                || "glass_pane".equals(shortName) || shortName.endsWith("_stained_glass_pane")) {
            String texName = shortName.replace("_pane", "");
            int t = findTile(texName);
            return new BlockVisual(t, t, t, MAT_OPAQUE, TINT_NONE, false, 128, true, false, 0xC8DCE8);
        }

        final boolean emissive = !unlitOverride && ("glowstone".equals(shortName) || "sea_lantern".equals(shortName)
                || "shroomlight".equals(shortName) || "magma_block".equals(shortName)
                || "jack_o_lantern".equals(shortName) || "lantern".equals(shortName) || "soul_lantern".equals(shortName)
                || "beacon".equals(shortName) || "end_rod".equals(shortName)
                || shortName.endsWith("_froglight") || "redstone_lamp".equals(shortName)
                || "copper_bulb".equals(shortName) || "campfire".equals(shortName) || "soul_campfire".equals(shortName)
                || "crying_obsidian".equals(shortName) || "nether_portal".equals(shortName)
                || "conduit".equals(shortName) || "respawn_anchor".equals(shortName));

        String base = stripShapeSuffix(shortName);
        int top = NO_TILE;
        int bot = NO_TILE;
        int side = NO_TILE;

        if ("snow_block".equals(base) || "powder_snow".equals(base)) {
            top = bot = side = findTile("snow");
        } else if ("podzol".equals(base)) {
            top = findTile("podzol_top");
            bot = findTile("dirt");
            side = findTile("podzol_side");
        } else if ("mycelium".equals(base)) {
            top = findTile("mycelium_top");
            bot = findTile("dirt");
            side = findTile("mycelium_side");
        } else if ("crimson_nylium".equals(base) || "warped_nylium".equals(base)) {
            top = findTile(base);
            bot = findTile("netherrack");
            side = findTile(base + "_side");
        } else if ("sandstone".equals(base) || "red_sandstone".equals(base)) {
            top = findTile(base + "_top");
            bot = findTile(base + "_bottom");
            side = findTile(base);
        } else if ("smooth_sandstone".equals(base) || "smooth_red_sandstone".equals(base)) {
            String src = base.replace("smooth_", "");
            top = bot = side = findTile(src + "_top");
        } else if ("quartz_block".equals(base)) {
            top = findTile("quartz_block_top");
            bot = findTile("quartz_block_bottom");
            side = findTile("quartz_block_side");
        } else if ("smooth_quartz".equals(base)) {
            top = bot = side = findTile("quartz_block_bottom");
        } else if ("smooth_stone".equals(base)) {
            top = bot = side = findTile("smooth_stone");
        } else if (base.endsWith("_log") || base.endsWith("_stem")) {
            top = bot = findTile(base + "_top");
            side = findTile(base);
        } else if (base.endsWith("_wood")) {
            String log = base.substring(0, base.length() - 5) + "_log";
            top = bot = side = findTile(log);
        } else if (base.endsWith("_hyphae")) {
            String stem = base.substring(0, base.length() - 7) + "_stem";
            top = bot = side = findTile(stem);
        } else if ("magma_block".equals(base)) {
            top = bot = side = findTile("magma");
        } else if ("dried_kelp_block".equals(base)) {
            top = findTile("dried_kelp_top");
            bot = findTile("dried_kelp_bottom");
            side = findTile("dried_kelp_side");
        } else {
            int exact = findTile(base);
            int topCand = findTile(base + "_top");
            int botCand = findTile(base + "_bottom");
            int sideCand = findTile(base + "_side");
            if (sideCand == NO_TILE) sideCand = findTile(base + "_front");
            if (topCand == NO_TILE) topCand = findTile(base + "_end");
            if (botCand == NO_TILE) botCand = topCand;

            top = topCand != NO_TILE ? topCand : exact;
            side = sideCand != NO_TILE ? sideCand : (exact != NO_TILE ? exact : top);
            bot = botCand != NO_TILE ? botCand : (exact != NO_TILE ? exact : top);
        }

        if (top == NO_TILE) top = side != NO_TILE ? side : bot;
        if (side == NO_TILE) side = top != NO_TILE ? top : bot;
        if (bot == NO_TILE) bot = side != NO_TILE ? side : top;

        final int fallbackRgb = OrionMcaChunkDecoder.fallbackRgbForBlock(fullName);
        final int matByte = emissive ? MAT_EMISSIVE : MAT_OPAQUE;
        final int lightFam = lightColorFamilyForBlock(fullName, unlitOverride);
        return new BlockVisual(top, bot, side, matByte, TINT_NONE, false, 255, false, true, fallbackRgb, lightFam);
    }

    private static String stripShapeSuffix(String name) {
        if (name.endsWith("_stairs")) {
            String b = name.substring(0, name.length() - 7);
            return b.endsWith("_brick") ? b + "s" : b;
        }
        if (name.endsWith("_slab")) {
            String b = name.substring(0, name.length() - 5);
            if ("smooth_stone".equals(b)) return "smooth_stone_slab_side";
            return b.endsWith("_brick") ? b + "s" : b;
        }
        if (name.endsWith("_wall")) {
            String b = name.substring(0, name.length() - 5);
            return b.endsWith("_brick") ? b + "s" : b;
        }
        if (name.endsWith("_fence") && !name.equals("nether_brick_fence")) {
            return name.substring(0, name.length() - 6) + "_planks";
        }
        if ("nether_brick_fence".equals(name)) {
            return "nether_bricks";
        }
        return name;
    }

    private static int findTile(String name) {
        if (name == null || name.isEmpty()) {
            return NO_TILE;
        }
        Integer id = spriteTiles.get(name);
        if (id != null) return id;
        id = spriteTiles.get("block/" + name);
        if (id != null) return id;
        id = spriteTiles.get("minecraft:block/" + name);
        return id != null ? id : NO_TILE;
    }

    private static void writeTileMip0(NativeImage src, NativeImage overlay, byte[] dst, int mip0Offset, int tileX, int tileY) {
        final int srcW = src.getWidth();
        final int srcH = src.getHeight();
        // 动画纹理竖向多帧，只采样第 0 帧
        final int frameH = (srcH > srcW && (srcH % srcW) == 0) ? srcW : srcH;
        final long ptr = src.getPointer();
        final int stride = srcW;

        long opaqueSumR = 0L;
        long opaqueSumG = 0L;
        long opaqueSumB = 0L;
        int opaqueCount = 0;

        final int[] tileRgba = new int[TILE_PIXELS * TILE_PIXELS * 4];
        for (int py = 0; py < TILE_PIXELS; py++) {
            final int y0 = py * frameH / TILE_PIXELS;
            final int y1 = Math.max(y0 + 1, (py + 1) * frameH / TILE_PIXELS);
            for (int px = 0; px < TILE_PIXELS; px++) {
                final int x0 = px * srcW / TILE_PIXELS;
                final int x1 = Math.max(x0 + 1, (px + 1) * srcW / TILE_PIXELS);
                long sr = 0L, sg = 0L, sb = 0L, sa = 0L;
                int cnt = 0;
                for (int sy = y0; sy < y1; sy++) {
                    for (int sx = x0; sx < x1; sx++) {
                        final long p = ptr + ((long) sy * stride + sx) * 4L;
                        final int r = MemoryUtil.memGetByte(p) & 0xFF;
                        final int g = MemoryUtil.memGetByte(p + 1L) & 0xFF;
                        final int b = MemoryUtil.memGetByte(p + 2L) & 0xFF;
                        final int a = MemoryUtil.memGetByte(p + 3L) & 0xFF;
                        sr += r;
                        sg += g;
                        sb += b;
                        sa += a;
                        cnt++;
                    }
                }
                final int r = cnt > 0 ? (int) ((sr + cnt / 2L) / cnt) : 0;
                final int g = cnt > 0 ? (int) ((sg + cnt / 2L) / cnt) : 0;
                final int b = cnt > 0 ? (int) ((sb + cnt / 2L) / cnt) : 0;
                final int a = cnt > 0 ? (int) ((sa + cnt / 2L) / cnt) : 0;
                final int idx = (py * TILE_PIXELS + px) * 4;
                tileRgba[idx] = r;
                tileRgba[idx + 1] = g;
                tileRgba[idx + 2] = b;
                tileRgba[idx + 3] = a;
                if (a >= 16) {
                    opaqueSumR += r;
                    opaqueSumG += g;
                    opaqueSumB += b;
                    opaqueCount++;
                }
            }
        }

        final int meanR = opaqueCount > 0 ? (int) (opaqueSumR / opaqueCount) : 128;
        final int meanG = opaqueCount > 0 ? (int) (opaqueSumG / opaqueCount) : 128;
        final int meanB = opaqueCount > 0 ? (int) (opaqueSumB / opaqueCount) : 128;

        if (overlay != null && overlay.getWidth() > 0 && overlay.getHeight() > 0 && overlay.getPointer() != 0L) {
            final int ovW = overlay.getWidth();
            final int ovH = overlay.getHeight();
            final int ovFrameH = (ovH > ovW && (ovH % ovW) == 0) ? ovW : ovH;
            final long ovPtr = overlay.getPointer();
            for (int py = 0; py < TILE_PIXELS; py++) {
                final int oy = Math.min(ovFrameH - 1, py * ovFrameH / TILE_PIXELS);
                for (int px = 0; px < TILE_PIXELS; px++) {
                    final int ox = Math.min(ovW - 1, px * ovW / TILE_PIXELS);
                    final long op = ovPtr + ((long) oy * ovW + ox) * 4L;
                    final int ovA = MemoryUtil.memGetByte(op + 3L) & 0xFF;
                    final int idx = (py * TILE_PIXELS + px) * 4;
                    if (ovA >= 16) {
                        final int ovR = MemoryUtil.memGetByte(op) & 0xFF;
                        final int ovG = MemoryUtil.memGetByte(op + 1L) & 0xFF;
                        final int ovB = MemoryUtil.memGetByte(op + 2L) & 0xFF;
                        final float alpha = ovA * (1.0f / 255.0f);
                        tileRgba[idx]     = Math.round(tileRgba[idx]     * (1.0f - alpha) + ovR * alpha);
                        tileRgba[idx + 1] = Math.round(tileRgba[idx + 1] * (1.0f - alpha) + ovG * alpha);
                        tileRgba[idx + 2] = Math.round(tileRgba[idx + 2] * (1.0f - alpha) + ovB * alpha);
                        tileRgba[idx + 3] = 255 - ovA;
                    } else {
                        tileRgba[idx + 3] = 255;
                    }
                }
            }
        }

        for (int py = 0; py < TILE_PIXELS; py++) {
            final int dstRow = mip0Offset + ((tileY + py) * ATLAS_SIZE + tileX) * 4;
            for (int px = 0; px < TILE_PIXELS; px++) {
                final int idx = (py * TILE_PIXELS + px) * 4;
                final int a = tileRgba[idx + 3];
                final int outOff = dstRow + px * 4;
                if (overlay != null) {
                    dst[outOff] = (byte) tileRgba[idx];
                    dst[outOff + 1] = (byte) tileRgba[idx + 1];
                    dst[outOff + 2] = (byte) tileRgba[idx + 2];
                    dst[outOff + 3] = (byte) a;
                } else {
                    dst[outOff] = (byte) (a < 16 ? meanR : tileRgba[idx]);
                    dst[outOff + 1] = (byte) (a < 16 ? meanG : tileRgba[idx + 1]);
                    dst[outOff + 2] = (byte) (a < 16 ? meanB : tileRgba[idx + 2]);
                    dst[outOff + 3] = (byte) (a < 16 ? 255 : a);
                }
            }
        }
    }

    private static void generateTileMipChain(byte[] buf, int[] mipOffsets, int tileId) {
        final int tileCol = tileId % GRID_TILES;
        final int tileRow = tileId / GRID_TILES;
        for (int mip = 1; mip < MIP_LEVELS; mip++) {
            final int prevSize = ATLAS_SIZE >> (mip - 1);
            final int curSize = ATLAS_SIZE >> mip;
            final int prevTileDim = TILE_PIXELS >> (mip - 1);
            final int curTileDim = TILE_PIXELS >> mip;
            final int prevOriginX = tileCol * prevTileDim;
            final int prevOriginY = tileRow * prevTileDim;
            final int curOriginX = tileCol * curTileDim;
            final int curOriginY = tileRow * curTileDim;
            final int prevOff = mipOffsets[mip - 1];
            final int curOff = mipOffsets[mip];

            for (int py = 0; py < curTileDim; py++) {
                for (int px = 0; px < curTileDim; px++) {
                    final int sx = prevOriginX + px * 2;
                    final int sy = prevOriginY + py * 2;
                    final int p00 = prevOff + (sy * prevSize + sx) * 4;
                    final int p10 = p00 + 4;
                    final int p01 = p00 + prevSize * 4;
                    final int p11 = p01 + 4;
                    final int dst = curOff + ((curOriginY + py) * curSize + (curOriginX + px)) * 4;
                    for (int c = 0; c < 4; c++) {
                        final int sum = (buf[p00 + c] & 0xFF) + (buf[p10 + c] & 0xFF)
                                + (buf[p01 + c] & 0xFF) + (buf[p11 + c] & 0xFF);
                        buf[dst + c] = (byte) ((sum + 2) >> 2);
                    }
                }
            }
        }
    }
}
