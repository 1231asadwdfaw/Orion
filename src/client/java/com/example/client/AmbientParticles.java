// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client;

import com.example.client.config.RTXSettingsConfig;
import net.minecraft.client.Minecraft;
import net.minecraft.client.multiplayer.ClientLevel;
import net.minecraft.client.renderer.texture.TextureAtlas;
import net.minecraft.client.renderer.texture.TextureAtlasSprite;
import net.minecraft.core.BlockPos;
import net.minecraft.core.particles.ParticleTypes;
import net.minecraft.core.particles.ParticleType;
import net.minecraft.resources.Identifier;
import net.minecraft.server.level.ParticleStatus;
import net.minecraft.tags.BlockTags;
import net.minecraft.tags.FluidTags;
import net.minecraft.world.level.biome.Biomes;
import net.minecraft.world.level.material.FlowingFluid;
import net.minecraft.world.level.Level;
import net.minecraft.world.level.LightLayer;
import net.minecraft.world.level.block.Blocks;
import net.minecraft.world.phys.Vec3;
import org.joml.Quaternionf;

import java.lang.ref.WeakReference;
import java.util.SplittableRandom;

/** Small client-only pool. Simulation runs at most once per game tick, after vanilla capture. */
public final class AmbientParticles {
    private static final int DUST = 0, LEAF = 1, EMBER = 2, SPRAY = 3, LAVA_DROP = 4, ASH = 5, SPORE = 6, SMOKE = 7;
    private static final int LIMIT = 24;
    private static final boolean ENABLED = !Boolean.getBoolean("orion.disableAmbientParticles");
    private static final class Mote {
        double x,y,z;
        float vx,vy,vz,phase,size;
        float lastX,lastY,lastZ;
        int kind, age, life, color, sprite, lastFrame;
    }
    private static final Mote[] pool = new Mote[LIMIT];
    private static final Identifier[] ids = {
        Identifier.withDefaultNamespace("generic_3"), Identifier.withDefaultNamespace("leaf_0"),
        Identifier.withDefaultNamespace("leaf_4"), Identifier.withDefaultNamespace("cherry_0"),
        Identifier.withDefaultNamespace("spark_0")
    };
    private static final TextureAtlasSprite[] sprites = new TextureAtlasSprite[ids.length];
    private static final SplittableRandom rng = new SplittableRandom();
    private static final BlockPos.MutableBlockPos probe = new BlockPos.MutableBlockPos();
    private static final Quaternionf rotation = new Quaternionf();
    private static WeakReference<ClientLevel> world = new WeakReference<>(null);
    private static long tick = Long.MIN_VALUE;
    private static int count, limit, sparks, frame;
    private static float windX,windZ;
    private static final int[] falls = new int[8 * 3];
    private static int fallCount;
    private static long fallTick;

    public static void beginFalls(ClientLevel level) {
        fallCount = 0;
        fallTick = level.getGameTime();
    }

    public static void addFall(int x, int y, int z) {
        if (!ENABLED || fallCount >= falls.length) return;
        falls[fallCount++] = x;
        falls[fallCount++] = y;
        falls[fallCount++] = z;
    }

    private static void spray(double x, double y, double z) {
        Mote drop = spawn(SPRAY,x,y,z,9+rng.nextInt(5),0xffc6ecff,0,0.026f+rng.nextFloat()*0.028f);
        drop.vx = (rng.nextFloat()-0.5f)*0.14f;
        drop.vz = (rng.nextFloat()-0.5f)*0.14f;
        drop.vy = 0.065f+rng.nextFloat()*0.095f;
    }
    static {
        for (int i=0; i<LIMIT; ++i) pool[i] = new Mote();
    }

    static void reset() {
        count = limit = sparks = fallCount = 0;
        tick = Long.MIN_VALUE;
        java.util.Arrays.fill(sprites,null);
    }

    private static Mote spawn(int kind, double x, double y, double z, int life, int color, int sprite, float size) {
        Mote m = pool[count++];
        m.kind = kind;
        m.x = x;
        m.y = y;
        m.z = z;
        m.age = 0;
        m.life = life;
        m.phase = rng.nextFloat()*6.2831853f;
        m.color = color;
        m.sprite = sprite;
        m.size = size;
        m.lastFrame = frame-1;
        m.vx = m.vy = m.vz = 0;
        return m;
    }

    // Reuse nearby flame events instead of scanning the world for emitters.
    public static void onFlame(ParticleType<?> type, double x, double y, double z) {
        if (!ENABLED || sparks >= 2 || count >= limit) return;
        boolean soul = type == ParticleTypes.SOUL_FIRE_FLAME;
        boolean fire = type == ParticleTypes.CAMPFIRE_COSY_SMOKE || type == ParticleTypes.CAMPFIRE_SIGNAL_SMOKE;
        boolean splash = type == ParticleTypes.SPLASH;
        if (!splash && !fire && !soul && type != ParticleTypes.FLAME && type != ParticleTypes.SMALL_FLAME) return;
        var mc = Minecraft.getInstance();
        if (mc.level == null || mc.level != world.get() || !mc.isSameThread()
                || mc.gameRenderer.mainCamera().position().distanceToSqr(x,y,z) > 100.0) return;
        if (splash) {
            ++sparks;
            spray(x,y+0.08,z);
            return;
        }
        if (!fire && rng.nextInt(3) != 0) return;
        ++sparks;
        Mote m = spawn(EMBER,x,y,z,10+rng.nextInt(12),soul ? 0xff47dfff : 0xffff781e,4,0.022f+rng.nextFloat()*0.018f);
        m.vx = (rng.nextFloat()-0.5f)*0.032f;
        m.vz = (rng.nextFloat()-0.5f)*0.032f;
        m.vy = 0.035f+rng.nextFloat()*0.044f;
    }

    // Slow gusts move across the basalt deltas. Same phase drives the fog.
    public static float ashGust(long time, int x, int z) {
        double wave = Math.sin(time*0.0065 + x*0.034 + z*0.021)
                + 0.35*Math.sin(time*0.013 - z*0.047);
        return (float)Math.clamp((wave-0.46)*1.15,0.0,1.0);
    }

    private static void netherAir(ClientLevel level, Vec3 eye) {
        var biome = level.getBiome(probe.set(eye.x,eye.y,eye.z));
        boolean basalt = biome.is(Biomes.BASALT_DELTAS);
        boolean soul = biome.is(Biomes.SOUL_SAND_VALLEY);
        boolean warped = biome.is(Biomes.WARPED_FOREST);
        boolean crimson = biome.is(Biomes.CRIMSON_FOREST);
        float gust = basalt ? ashGust(tick,probe.getX(),probe.getZ()) : 0;
        int attempts = 1 + (int)(2*gust);
        for (int i=0; i<attempts && count<limit-3; ++i) {
            double x=eye.x+rng.nextDouble(-6,6), z=eye.z+rng.nextDouble(-6,6);
            double y=eye.y+rng.nextDouble(-2,4);
            if (soul) {
                probe.set(x,eye.y,z);
                for (int j=0; j<5 && level.isEmptyBlock(probe); ++j) probe.setY(probe.getY()-1);
                if (!level.getBlockState(probe).isSolidRender()) continue;
                y=probe.getY()+rng.nextDouble(1.10,1.65);
            }
            if (!level.isEmptyBlock(probe.set(x,y,z))) continue;
            boolean lit = soul || warped || crimson || (!basalt && rng.nextInt(4)==0);
            int color = soul ? 0xff42caff : warped ? 0xff21edca : crimson ? 0xffff4762
                    : lit ? 0xffff8125 : basalt ? 0xff938c88 : 0xff75615c;
            Mote m=spawn(lit ? SPORE : ASH,x,y,z,40+rng.nextInt(20),color,0,
                    (soul ? 0.034f : 0.012f)+rng.nextFloat()*0.012f);
            m.vx=0.013f+0.09f*gust;
            m.vy=lit ? 0.008f : -0.023f;
            m.vz=0.008f+0.035f*gust;
        }
    }

    private static void lavaBurst(double x,double y,double z,boolean impact) {
        for(int j=0; j<(impact ? 5 : 3) && count<limit; ++j) {
            Mote m=spawn(j==0 ? EMBER : LAVA_DROP,x,y,z,j==0 ? 23 : 15,
                    j==0 ? 0xffffb83d : 0xffff5813,j==0 ? 4 : 0,j==0 ? 0.019f : 0.036f);
            float spread=impact ? 0.26f : 0.14f;
            m.vx=(rng.nextFloat()-0.5f)*spread;
            m.vz=(rng.nextFloat()-0.5f)*spread;
            m.vy=(impact ? 0.19f : 0.13f)+rng.nextFloat()*0.09f;
        }
        if (count<limit) {
            Mote smoke=spawn(SMOKE,x,y+0.12,z,27,0xff4b4140,0,0.07f);
            smoke.vy=0.045f;
        }
    }

    private static void step(ClientLevel level, Vec3 eye, int elapsed) {
        sparks = 0;
        var wind = RTXSettingsConfig.getWindSettings();
        double angle = Math.toRadians(wind.angleDeg());
        float speed = wind.strength()*(1.0f + 0.32f*wind.gust()*(float)Math.sin(tick*0.071));
        windX = (float)Math.cos(angle)*speed;
        windZ = (float)Math.sin(angle)*speed;
        boolean sunny = level.dimension() == Level.OVERWORLD && level.isBrightOutside() && ClientWeather.current().total() <= 0.01f;
        for (int i=count-1; i>=0; --i) {
            Mote m = pool[i];
            m.age += elapsed;
            m.x += m.vx*elapsed;
            m.y += m.vy*elapsed;
            m.z += m.vz*elapsed;
            probe.set(m.x,m.y,m.z);
            if (m.age >= m.life || eye.distanceToSqr(m.x,m.y,m.z)>144.0 ||
                    (m.kind == DUST && (!sunny || level.getBrightness(LightLayer.SKY,probe)<13)) ||
                    (!level.isEmptyBlock(probe) && !(m.kind == EMBER && m.age < 5))) {
                pool[i] = pool[--count];
                pool[count] = m;
                continue;
            }
            if (m.kind == SPRAY || m.kind == LAVA_DROP) {
                m.vy -= 0.025f*elapsed;
                continue;
            }
            float wave = (float)Math.sin(m.phase + m.age*0.19f);
            if (m.kind == ASH || m.kind == SPORE || m.kind == SMOKE) {
                m.vz += wave*0.0016f;
                if (m.kind == SMOKE) m.size += 0.002f*elapsed;
            } else if (m.kind == LEAF) {
                m.vx = 0.028f*windX + wave*0.032f;
                m.vz = 0.028f*windZ + (float)Math.cos(m.phase+m.age*0.13f)*0.026f;
                m.vy = -0.047f + wave*0.011f;
            } else if (m.kind == DUST) {
                m.vx = 0.005f*windX + wave*0.003f;
                m.vz = 0.005f*windZ - wave*0.003f;
                m.vy = 0.002f + wave*0.004f;
            } else {
                m.vx = m.vx*0.94f + 0.001f*windX;
                m.vz = m.vz*0.94f + 0.001f*windZ;
                m.vy *= 0.96f;
            }
        }
        if (level.dimension() == Level.NETHER) {
            if (count<limit-3 && tick%4==0) netherAir(level,eye);
            if (count>=limit || tick%5!=0) return;
            // Reuse the twelve pool probes. Follow a falling stream at most four blocks.
            for (int i=0; i<12; ++i) {
                probe.set(eye.x+rng.nextDouble(-6,6),eye.y-rng.nextDouble(0,7),eye.z+rng.nextDouble(-6,6));
                var fluid=level.getFluidState(probe);
                if (!fluid.is(FluidTags.LAVA)) continue;
                if (fluid.hasProperty(FlowingFluid.FALLING) && fluid.getValue(FlowingFluid.FALLING)) {
                    for (int j=0; j<4; ++j) {
                        var below=level.getBlockState(probe.below());
                        if (below.isSolidRender() || below.getFluidState().isSource()) {
                            int side=rng.nextInt(4);
                            int dx=side==0 ? 1 : side==1 ? -1 : 0;
                            int dz=side==2 ? 1 : side==3 ? -1 : 0;
                            double x=probe.getX()+0.5+dx*0.62, z=probe.getZ()+0.5+dz*0.62;
                            double y=probe.getY()+0.09;
                            if (level.isEmptyBlock(probe.set(x,y,z))) lavaBurst(x,y,z,true);
                            break;
                        }
                        if (!below.getFluidState().is(FluidTags.LAVA)) break;
                        probe.setY(probe.getY()-1);
                    }
                    break;
                }
                if (!level.isEmptyBlock(probe.above())) continue;
                lavaBurst(probe.getX()+rng.nextDouble(0.2,0.8),
                        probe.getY()+fluid.getHeight(level,probe)+0.04,
                        probe.getZ()+rng.nextDouble(0.2,0.8),false);
                break;
            }
            return;
        }
        if (count >= limit || level.dimension() != Level.OVERWORLD) return;
        // One candidate every other tick. Spawn just outside the falling column.
        if (fallCount > 0 && tick >= fallTick && tick-fallTick <= 25 && (tick & 1L) == 0) {
            int i = 3*rng.nextInt(fallCount/3);
            int side = rng.nextInt(4);
            double x = falls[i]+0.5+(side == 0 ? 0.61 : side == 1 ? -0.61 : 0);
            double y = falls[i+1]+0.04;
            double z = falls[i+2]+0.5+(side == 2 ? 0.61 : side == 3 ? -0.61 : 0);
            probe.set(x,y,z);
            if (eye.distanceToSqr(x,y,z)<100 && level.isEmptyBlock(probe)) spray(x,y,z);
            if (count >= limit) return;
        }
        // Sample a handful of canopy positions, never a cube or a height map.
        if ((tick & 1L) == 0) for (int i=0; i<10; ++i) {
            probe.set(eye.x+rng.nextDouble(-5,5),eye.y+rng.nextDouble(0.5,6.5),eye.z+rng.nextDouble(-5,5));
            var state = level.getBlockState(probe);
            if (!state.is(BlockTags.LEAVES)) continue;
            int y = probe.getY();
            probe.setY(y-1);
            if (!level.isEmptyBlock(probe)) continue;
            boolean cherry = state.is(Blocks.CHERRY_LEAVES);
            int tint = cherry ? 0xffffffff : 0xff000000 | level.getBiome(probe).value().getFoliageColor();
            Mote leaf = spawn(LEAF,probe.getX()+rng.nextDouble(),y-0.08,probe.getZ()+rng.nextDouble(),
                    70+rng.nextInt(44),tint,cherry ? 3 : 1+rng.nextInt(2),0.052f+rng.nextFloat()*0.041f);
            leaf.vy = -0.04f;
            break;
        }
        if (!sunny || count >= limit || tick%4 != 0) return;
        double x = eye.x+rng.nextDouble(-4,4), y = eye.y+rng.nextDouble(-1.5,2.5), z = eye.z+rng.nextDouble(-4,4);
        probe.set(x,y,z);
        if (level.isEmptyBlock(probe) && level.getBrightness(LightLayer.SKY,probe)>=14)
            spawn(DUST,x,y,z,44+rng.nextInt(28),0xffffefc6,0,0.011f+rng.nextFloat()*0.009f);
    }

    static void append(TextureAtlas atlas, int budget, int spare) {
        if (!ENABLED) return;
        var mc = Minecraft.getInstance();
        var level = mc.level;
        ParticleStatus setting = mc.options.particles().get();
        if (level == null || level != world.get()) {
            reset();
            world = new WeakReference<>(level);
        }
        limit = Math.min(spare,Math.min(budget/8,setting == ParticleStatus.ALL ? LIMIT : 10));
        if (level == null || setting == ParticleStatus.MINIMAL || limit <= 0) {
            limit = count = 0;
            return;
        }
        var camera = mc.gameRenderer.mainCamera();
        Vec3 eye = camera.position();
        long now = level.getGameTime();
        if (now != tick) {
            if (tick == Long.MIN_VALUE || now < tick || now-tick > 5) count = 0;
            int elapsed = count == 0 ? 1 : (int)(now-tick);
            tick = now;
            step(level,eye,elapsed);
        }
        count = Math.min(count,limit);
        ++frame;
        float partial = mc.getDeltaTracker().getGameTimeDeltaPartialTick(false);
        var forward = camera.forwardVector();
        for (int i=0; i<count; ++i) {
            Mote m = pool[i];
            float x = (float)(m.x-eye.x)+partial*m.vx, y = (float)(m.y-eye.y)+partial*m.vy, z = (float)(m.z-eye.z)+partial*m.vz;
            float d2 = x*x+y*y+z*z;
            float range = m.kind == DUST ? 6 : m.kind == LEAF ? 12 : 10;
            if (d2 < 0.36f || d2 >= range*range || forward.dot(x,y,z) < 0.05f) continue;
            var sprite = sprites[m.sprite];
            if (sprite == null) sprites[m.sprite] = sprite = atlas.getSprite(ids[m.sprite]);
            if (sprite == atlas.missingSprite()) continue;
            float age = m.age+partial;
            float fade = Math.min(1,Math.min(age,m.life-age)*(m.kind >= EMBER ? 0.55f : 0.14f));
            fade *= Math.min(1,(1-d2/(range*range))*4);
            if (fade < 0.08f) continue;
            rotation.set(camera.rotation());
            if (m.kind == LEAF) rotation.rotateZ(m.phase+age*0.075f).rotateX(0.95f*(float)Math.sin(m.phase+age*0.14f));
            boolean moving = m.lastFrame == frame-1;
            ParticleRtCapture.appendAmbient(sprite,x,y,z,m.size*fade,rotation,m.color,m.kind == EMBER || m.kind == LAVA_DROP || m.kind == SPORE,
                    moving ? m.lastX-x : 0, moving ? m.lastY-y : 0, moving ? m.lastZ-z : 0);
            m.lastX=x; m.lastY=y; m.lastZ=z; m.lastFrame=frame;
        }
    }
}
