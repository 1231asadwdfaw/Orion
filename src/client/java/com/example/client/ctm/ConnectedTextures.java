// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.ctm;

import net.minecraft.client.Minecraft;
import net.minecraft.client.model.geom.builders.UVPair;
import net.minecraft.client.renderer.block.BlockAndTintGetter;
import net.minecraft.client.renderer.block.dispatch.BlockStateModelPart;
import net.minecraft.client.renderer.texture.SpriteLoader;
import net.minecraft.client.renderer.texture.TextureAtlasSprite;
import net.minecraft.client.resources.model.geometry.BakedQuad;
import net.minecraft.core.BlockPos;
import net.minecraft.core.Direction;
import net.minecraft.core.registries.BuiltInRegistries;
import net.minecraft.resources.Identifier;
import net.minecraft.util.RandomSource;
import net.minecraft.world.level.block.state.BlockState;
import java.util.*;

public final class ConnectedTextures {
    private record Bound(CtmLoader.Rule rule, TextureAtlasSprite[] tiles, int order) {}
    private record Atlas(Map<Identifier,List<Bound>> byBlock, Map<Identifier,List<Bound>> bySprite,
                         BitSet pixels, int width, int height) {}
    private static volatile Atlas active;
    private static final class Scratch {
        final BlockPos.MutableBlockPos pos = new BlockPos.MutableBlockPos();
        final List<BlockStateModelPart> parts = new ArrayList<>();
        final RandomSource random = RandomSource.create(0L);
    }
    private static final ThreadLocal<Scratch> WORK = ThreadLocal.withInitial(Scratch::new);
    private static final int[] DX = {-1,1,0,0,-1,1,-1,1};
    private static final int[] DY = {0,0,-1,1,-1,-1,1,1};

    public static void bind(SpriteLoader.Preparations atlas) {
        List<CtmLoader.Rule> rules = null;
        for (var sprite : atlas.regions().values()) {
            rules = CtmLoader.take(sprite.contents());
            if (rules != null) break;
        }
        if (rules == null) {
            active = null;
            return;
        }
        Atlas next = new Atlas(new HashMap<>(),new HashMap<>(),new BitSet(),atlas.width(),atlas.height());
        int order = 0;
        for (var rule : rules) {
            var tiles = rule.tiles().stream().map(atlas.regions()::get).toArray(TextureAtlasSprite[]::new);
            if (Arrays.stream(tiles).anyMatch(Objects::isNull)) continue;
            Bound bound = new Bound(rule,tiles,order++);
            for (Identifier id : rule.blocks()) next.byBlock.computeIfAbsent(id,k -> new ArrayList<>()).add(bound);
            if (rule.blocks().isEmpty())
                for (Identifier id : rule.sprites()) next.bySprite.computeIfAbsent(id,k -> new ArrayList<>()).add(bound);
            for (var tile : tiles) {
                for (int y = tile.getY(); y < tile.getY()+tile.contents().height(); ++y) {
                    int start = y * next.width + tile.getX();
                    next.pixels.set(start,start+tile.contents().width());
                }
            }
        }
        active = next;
        System.out.println("[Orion CTM] Bound " + order + " rules");
    }

    public static boolean isConnectedUv(float u, float v) {
        Atlas a = active;
        return a != null && u >= 0 && u < 1 && v >= 0 && v < 1
                && a.pixels.get((int)(v*a.height)*a.width + (int)(u*a.width));
    }

    private static Bound match(List<Bound> rules, Identifier sprite, Direction face) {
        if (rules != null) for (var bound : rules) {
            var r = bound.rule;
            if (r.faces().contains(face) && (r.sprites().isEmpty() || r.sprites().contains(sprite))) return bound;
        }
        return null;
    }

    public static BakedQuad resolve(BakedQuad q, BlockAndTintGetter level, BlockState state, BlockPos pos) {
        Atlas atlas = active;
        if (atlas == null) return q;
        var m = q.materialInfo();
        var source = m.sprite();
        Identifier id = source.contents().name();
        Bound b = match(atlas.byBlock.get(BuiltInRegistries.BLOCK.getKey(state.getBlock())),id,q.direction());
        Bound t = match(atlas.bySprite.get(id),id,q.direction());
        if (t != null && (b == null || t.order < b.order)) b = t;
        if (b == null) return q;
        int index = 0;
        if (b.rule.method().equals("random")) {
            index = b.rule.pattern().random(pos.getX(),pos.getY(),pos.getZ(),q.direction().ordinal(),b.tiles.length);
        } else if (!b.rule.method().equals("fixed")) {
            // Derive face axes from the actual baked UVs, including rotated and mirrored models.
            Direction right = axis(q,true), down = axis(q,false);
            if (right == null || down == null || right.getAxis() == down.getAxis()
                    || right.getAxis() == q.direction().getAxis() || down.getAxis() == q.direction().getAxis()) return q;
            if (b.rule.method().equals("repeat")) {
                TilePattern pattern = b.rule.pattern();
                if (pattern.symmetry().equals("opposite") && (q.direction().ordinal() & 1) != 0) {
                    if (q.direction().getAxis() == Direction.Axis.Y) down = down.getOpposite();
                    else right = right.getOpposite();
                }
                index = pattern.repeat(project(pos,right),project(pos,down));
            } else {
                index = connectedIndex(q,level,state,pos,b,source,right,down);
            }
        }
        var dst = b.tiles[index];
        var info = new BakedQuad.MaterialInfo(dst,m.layer(),m.itemRenderType(),m.itemGlintRenderType(),
                m.itemGlintSpecialRenderType(),m.tintIndex(),m.shadeDirectionOverride(),m.lightEmission());
        return new BakedQuad(q.position0(),q.position1(),q.position2(),q.position3(),
                uv(q.packedUV0(),source,dst),uv(q.packedUV1(),source,dst),
                uv(q.packedUV2(),source,dst),uv(q.packedUV3(),source,dst),q.direction(),info);
    }

    private static int project(BlockPos p, Direction axis) {
        int value = p.getX()*axis.getStepX()+p.getY()*axis.getStepY()+p.getZ()*axis.getStepZ();
        return axis.getAxisDirection() == Direction.AxisDirection.NEGATIVE ? value-1 : value;
    }

    private static int connectedIndex(BakedQuad q, BlockAndTintGetter level, BlockState state, BlockPos pos,
                                      Bound b, TextureAtlasSprite source, Direction right, Direction down) {
        var work = WORK.get();
        var scratch = work.pos;
        int mask = 0;
        boolean vertical = b.rule.method().equals("vertical");
        int end = vertical ? 4 : b.rule.method().equals("horizontal") ? 2 : 8;
        for (int i = vertical ? 2 : 0; i < end; ++i) {
            int dx = DX[i], dy = DY[i];
            if (i >= 4 && ((mask & (dx < 0 ? 1 : 2)) == 0 || (mask & (dy < 0 ? 4 : 8)) == 0)) continue;
            scratch.set(pos.getX()+dx*right.getStepX()+dy*down.getStepX(),
                        pos.getY()+dx*right.getStepY()+dy*down.getStepY(),
                        pos.getZ()+dx*right.getStepZ()+dy*down.getStepZ());
            BlockState neighbor = level.getBlockState(scratch);
            boolean connects = switch (b.rule.connect()) {
                case "state" -> state == neighbor;
                case "tile" -> sameTile(neighbor,work,q.direction(),source);
                default -> neighbor.getBlock() == state.getBlock();
            };
            if (connects) mask |= 1 << i;
        }
        return switch (b.rule.method()) {
            case "horizontal" -> linear(mask & 3);
            case "vertical" -> linear(((mask & 4) >> 1) | ((mask & 8) >> 3));
            default -> CtmLayout.index(mask);
        };
    }

    private static int linear(int bits) {
        return switch (bits) { case 2 -> 0; case 3 -> 1; case 1 -> 2; default -> 3; };
    }

    private static boolean sameTile(BlockState state, Scratch work, Direction face, TextureAtlasSprite sprite) {
        if (state.isAir()) return false;
        var model = Minecraft.getInstance().getModelManager().getBlockStateModelSet().get(state);
        work.random.setSeed(state.getSeed(work.pos));
        try {
            model.collectParts(work.random,work.parts);
            for (var part : work.parts) {
                for (var q : part.getQuads(face)) if (q.materialInfo().sprite() == sprite) return true;
                for (var q : part.getQuads(null))
                    if (q.direction() == face && q.materialInfo().sprite() == sprite) return true;
            }
            return false;
        } finally {
            work.parts.clear();
        }
    }

    private static Direction axis(BakedQuad q, boolean u) {
        for (int i = 1; i <= 3; i += 2) {
            float du = UVPair.unpackU(q.packedUV(i))-UVPair.unpackU(q.packedUV0());
            float dv = UVPair.unpackV(q.packedUV(i))-UVPair.unpackV(q.packedUV0());
            float delta = u ? du : dv;
            if (Math.abs(delta) <= Math.abs(u ? dv : du)) continue;
            var a = q.position0();
            var b = q.position(i);
            return Direction.getApproximateNearest((b.x()-a.x())*delta,(b.y()-a.y())*delta,(b.z()-a.z())*delta);
        }
        return null;
    }

    private static long uv(long packed, TextureAtlasSprite src, TextureAtlasSprite dst) {
        float u = (UVPair.unpackU(packed)-src.getU0())/(src.getU1()-src.getU0());
        float v = (UVPair.unpackV(packed)-src.getV0())/(src.getV1()-src.getV0());
        return UVPair.pack(dst.getU(u),dst.getV(v));
    }
}
