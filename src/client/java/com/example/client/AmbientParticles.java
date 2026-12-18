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
import net.minecraft.world.level.Level;
import net.minecraft.world.level.LightLayer;
import net.minecraft.world.level.block.Blocks;
import net.minecraft.world.phys.Vec3;
import org.joml.Quaternionf;

import java.lang.ref.WeakReference;
import java.util.SplittableRandom;

/** Small client-only pool. Simulation runs at most once per game tick, after vanilla capture. */
public final class AmbientParticles {
    private static final int DUST = 0, LEAF = 1, EMBER = 2, SPRAY = 3;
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

    private static void step(ClientLevel level, Vec3 eye, int elapsed) {
        sparks = 0;
        var wind = RTXSettingsConfig.getWindSettings();
        double angle = Math.toRadians(wind.angleDeg());
        float speed = wind.strength()*(1.0f + 0.32f*wind.gust()*(float)Math.sin(tick*0.071));
        windX = (float)Math.cos(angle)*speed;
        windZ = (float)Math.sin(angle)*speed;
        boolean sunny = level.dimension() == Level.OVERWORLD && level.isBrightOutside() && !level.isRaining();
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
            if (m.kind == SPRAY) {
                m.vy -= 0.025f*elapsed;
                continue;
            }
            float wave = (float)Math.sin(m.phase + m.age*0.19f);
            if (m.kind == LEAF) {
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
            ParticleRtCapture.appendAmbient(sprite,x,y,z,m.size*fade,rotation,m.color,m.kind == EMBER,
                    moving ? m.lastX-x : 0, moving ? m.lastY-y : 0, moving ? m.lastZ-z : 0);
            m.lastX=x; m.lastY=y; m.lastZ=z; m.lastFrame=frame;
        }
    }
}
