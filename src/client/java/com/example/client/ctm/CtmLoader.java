// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.ctm;

import com.example.client.access.SpriteContentsExtension;
import com.mojang.blaze3d.platform.NativeImage;
import net.minecraft.client.renderer.texture.SpriteContents;
import net.minecraft.client.renderer.texture.atlas.SpriteResourceLoader;
import net.minecraft.client.resources.metadata.animation.FrameSize;
import net.minecraft.core.Direction;
import net.minecraft.resources.Identifier;
import net.minecraft.server.packs.resources.ResourceManager;

import java.io.IOException;
import java.util.*;

public final class CtmLoader {
    record Rule(Set<Identifier> blocks, Set<Identifier> sprites, Set<Direction> faces,
                String connect, String method, List<Identifier> tiles, TilePattern pattern) {}
    // Keep in-flight reloads separate. Failed reloads must not pin their sprite data.
    private static final Map<SpriteContents,List<Rule>> pending = Collections.synchronizedMap(new WeakHashMap<>());

    static List<Rule> take(SpriteContents key) {
        return pending.remove(key);
    }

    public static List<SpriteContents> prepare(ResourceManager resources, List<SpriteContents> originals) {
        var files = resources.listResources("optifine/ctm", id -> id.getPath().endsWith(".properties"));
        if (files.isEmpty() || originals.isEmpty()) return originals;
        var loader = SpriteResourceLoader.create(Set.of());
        Map<Identifier,SpriteContents> extras = new LinkedHashMap<>();
        List<Rule> rules = new ArrayList<>();
        for (var entry : new TreeMap<>(files).entrySet()) {
            Identifier file = entry.getKey();
            try (var input = entry.getValue().open()) {
                Properties p = new Properties();
                p.load(input);
                String method = p.getProperty("method","ctm").trim();
                int count = switch (method) {
                    case "ctm" -> 47;
                    case "ctm_compact" -> 5;
                    case "horizontal", "vertical" -> 4;
                    case "fixed" -> 1;
                    case "random", "repeat" -> -1;
                    default -> 0;
                };
                if (count == 0 || p.containsKey("biomes") || p.containsKey("heights")
                        || p.containsKey("minHeight") || p.containsKey("maxHeight") || p.containsKey("name")
                        || Boolean.parseBoolean(p.getProperty("innerSeams"))
                        || p.stringPropertyNames().stream().anyMatch(k -> k.startsWith("ctm."))) continue;
                var blocks = ids(p.getProperty("matchBlocks",""), false);
                var sprites = ids(p.getProperty("matchTiles",""), true);
                if (blocks.isEmpty() && sprites.isEmpty()) {
                    String path = file.getPath();
                    sprites = ids(path.substring(path.lastIndexOf('/') + 1, path.length()-11), true);
                }
                String connect = p.getProperty("connect", blocks.isEmpty() ? "tile" : "block").trim();
                if (!Set.of("block","state","tile").contains(connect)) continue;
                Set<Direction> faces = faces(p.getProperty("faces","all"));
                List<Identifier> sources = tiles(file, p.getProperty("tiles", count == 47 ? "0-46" : ""), count < 0 ? 4096 : count);
                if (sources.isEmpty()) continue;
                if (count < 0) count = sources.size();
                TilePattern pattern = TilePattern.parse(p,method,count);
                if (sources.size() != count || sources.stream().anyMatch(id -> resources.getResource(id).isEmpty())) continue;
                List<Identifier> targets = new ArrayList<>();
                if (method.equals("ctm_compact")) {
                    compact(resources, file, sources, targets, extras);
                } else {
                    for (Identifier source : sources) {
                        Identifier id = Identifier.fromNamespaceAndPath("orion", "ctm/" + source.getNamespace() + "/" + source.getPath());
                        if (!extras.containsKey(id)) {
                            var sprite = loader.loadSprite(id, resources.getResource(source).orElseThrow());
                            if (sprite == null) throw new IOException("Invalid CTM sprite " + source);
                            extras.put(id, sprite);
                            var ext = (SpriteContentsExtension) sprite;
                            ext.fabric_setNormalImage(read(resources, sibling(source,"_n")));
                            ext.fabric_setSpecularImage(read(resources, sibling(source,"_s")));
                        }
                        targets.add(id);
                    }
                }
                rules.add(new Rule(blocks, sprites, faces, connect, method, targets, pattern));
            } catch (IOException | RuntimeException e) {
                System.err.println("[Orion CTM] Skipped " + file + " (" + e.getMessage() + ")");
            }
        }
        Set<Identifier> used = new HashSet<>();
        for (Rule r : rules) used.addAll(r.tiles);
        var result = new ArrayList<>(originals);
        extras.forEach((id,s) -> { if (used.contains(id)) result.add(s); else s.close(); });
        if (!rules.isEmpty()) pending.put(result.getLast(), rules);
        return result;
    }

    private static Set<Identifier> ids(String value, boolean texture) {
        Set<Identifier> ids = new HashSet<>();
        for (String token : value.trim().split("\\s+")) {
            if (token.isEmpty()) continue;
            if (token.contains("=")) throw new IllegalArgumentException("State filters not supported");
            Identifier id = Identifier.parse(token.replaceFirst("\\.png$", ""));
            String path = id.getPath().replaceFirst("^textures/", "");
            if (texture && !path.contains("/")) path = "block/" + path;
            ids.add(Identifier.fromNamespaceAndPath(id.getNamespace(), path));
        }
        return ids;
    }

    private static Set<Direction> faces(String value) {
        Set<Direction> set = EnumSet.noneOf(Direction.class);
        for (String face : value.trim().split("\\s+")) {
            switch (face) {
                case "all" -> set.addAll(EnumSet.allOf(Direction.class));
                case "sides" -> set.addAll(EnumSet.of(Direction.NORTH,Direction.SOUTH,Direction.WEST,Direction.EAST));
                case "top" -> set.add(Direction.UP);
                case "bottom" -> set.add(Direction.DOWN);
                default -> set.add(Direction.valueOf(face.toUpperCase(Locale.ROOT)));
            }
        }
        return set;
    }

    private static List<Identifier> tiles(Identifier file, String value, int count) {
        String dir = file.getPath().substring(0, file.getPath().lastIndexOf('/') + 1);
        List<Identifier> result = new ArrayList<>();
        for (String token : value.trim().split("\\s+")) {
            if (token.isEmpty()) continue;
            if (token.matches("[0-9]+-[0-9]+")) {
                String[] range = token.split("-");
                int first = Integer.parseInt(range[0]), last = Integer.parseInt(range[1]);
                if (last < first || last - first >= count) return List.of();
                for (int i = 0; i <= last-first; i++)
                    result.add(Identifier.fromNamespaceAndPath(file.getNamespace(), dir + (first+i) + ".png"));
            } else {
                String path = token.replaceFirst("^\\./", "").replaceFirst("\\.png$", "") + ".png";
                if (path.startsWith("~/")) path = "optifine/" + path.substring(2);
                if (!path.startsWith("textures/") && !path.startsWith("optifine/")) path = dir + path;
                result.add(Identifier.fromNamespaceAndPath(file.getNamespace(), path));
            }
            if (result.size() > count) return List.of();
        }
        return result;
    }

    private static Identifier sibling(Identifier id, String suffix) {
        return Identifier.fromNamespaceAndPath(id.getNamespace(), id.getPath().replaceFirst("\\.png$", suffix + ".png"));
    }

    private static NativeImage read(ResourceManager rm, Identifier id) throws IOException {
        var resource = rm.getResource(id);
        if (resource.isEmpty()) return null;
        try (var input = resource.get().open()) { return NativeImage.read(input); }
    }

    // Precompose compact tiles once so meshes still contain just one quad per face.
    private static void compact(ResourceManager rm, Identifier file, List<Identifier> sources,
                                List<Identifier> targets, Map<Identifier,SpriteContents> extras) throws IOException {
        for (String suffix : List.of("", "_n", "_s")) {
            NativeImage[] images = new NativeImage[5];
            try {
                for (int i = 0; i < 5; ++i) images[i] = read(rm, sibling(sources.get(i), suffix));
                if (Arrays.stream(images).anyMatch(Objects::isNull)) {
                    if (suffix.isEmpty()) throw new IOException("Missing compact tile");
                    continue;
                }
                int size = images[0].getWidth();
                if (size % 2 != 0 || Arrays.stream(images).anyMatch(im -> im.getHeight()!=size || im.getWidth()!=size))
                    throw new IOException("Compact tiles must be equal, square and even-sized");
                for (int i = 0; i < 47; ++i) {
                    Identifier id = Identifier.fromNamespaceAndPath("orion","ctm/compact/" + file.getNamespace() + "/" + file.getPath() + "/" + i);
                    NativeImage out = new NativeImage(size, size, false);
                    for (int q = 0; q < 4; ++q) {
                        NativeImage im = images[CtmLayout.compact(CtmLayout.MASK[i], q)];
                        int x0 = (q & 1) * size/2, y0 = (q >> 1) * size/2;
                        for (int y = y0; y < y0+size/2; ++y)
                            for (int x = x0; x < x0+size/2; ++x) out.setPixel(x,y,im.getPixel(x,y));
                    }
                    if (suffix.isEmpty()) {
                        extras.put(id, new SpriteContents(id, new FrameSize(size,size),out));
                        targets.add(id);
                    } else {
                        var ext = (SpriteContentsExtension) extras.get(id);
                        if (suffix.equals("_n")) ext.fabric_setNormalImage(out);
                        else ext.fabric_setSpecularImage(out);
                    }
                }
            } finally {
                for (NativeImage image : images) if (image != null) image.close();
            }
        }
    }
}
