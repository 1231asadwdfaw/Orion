// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef ORION_GLASS_DETAIL_GLSL
#define ORION_GLASS_DETAIL_GLSL
#ifndef GLASS_EDGE_BEVEL
#define GLASS_EDGE_BEVEL 1
#endif
#ifndef GLASS_WALL_RAIN
#define GLASS_WALL_RAIN 1
#endif
#ifndef GLASS_INCLUSIONS
#define GLASS_INCLUSIONS 1
#endif
#ifndef GLASS_BACKLIGHT
#define GLASS_BACKLIGHT 1
#endif
#ifndef GLASS_EXIT_TIR
#define GLASS_EXIT_TIR 1
#endif

#if GLASS_WALL_RAIN
// Stable coordinates on the physical face, independent of viewer and frame.
// A descending bead collects two pinned beads. Its area grows as they drain,
// and a thin trail dries behind it while new pinning sites refill.
vec3 glassRainField(vec2 uv, float seconds, float density, float size)
{
    vec2 p = uv * inversesqrt(size);
    vec2 grid = p * vec2(5.4, 1.18);
    grid.y += rainPuddleHash(vec2(floor(grid.x), 31.7));
    vec2 cell = floor(grid);
    vec2 f = fract(grid);
    float seed = rainPuddleHash(cell + 11.3);
    float enabled = smoothstep(seed,seed+0.13,density*1.13);
    vec3 water = vec3(0.0);
    if(enabled > 0.0)
    {
        float k = rainPuddleHash(cell - 23.2);
        float phase = fract(seconds * (0.155 + 0.14*k) + rainPuddleHash(cell + 4.8));
        float run = 0.36*smoothstep(0.10,0.41,phase)
                  + 0.64*smoothstep(0.42,0.87,phase);
        float y = 0.86 - 0.73*run;
        float dy = f.y-y;
        float dx = f.x - (0.34 + 0.32*k) - 0.041*sin(f.y*11.0 + seed*6.28);
        float a = 1.0-smoothstep(0.54,0.61,y);
        float b = 1.0-smoothstep(0.28,0.35,y);
        float headLife = smoothstep(0.0,0.12,phase)*(1.0-smoothstep(0.86,1.0,phase));
        float radius = sqrt(1.0 + 0.36*a + 0.28*b);
        water = wallWaterBead(vec2(dx*8.8,dy*29.0)/radius)*headLife;

        // Pull the smaller drops towards the moving centre just before contact.
        float refill = smoothstep(0.76,1.0,phase);
        float side = seed < 0.5 ? -1.0 : 1.0;
        vec2 pinA = vec2(dx-side*0.125*(1.0-a),f.y-mix(0.575,y,a));
        vec2 pinB = vec2(dx+side*0.135*(1.0-b),f.y-mix(0.315,y,b));
        water += wallWaterBead(pinA*vec2(14.0,56.0))*(1.0-a);
        water += wallWaterBead(pinB*vec2(16.0,62.0))*(1.0-b);
        if(refill > 0.0)
        {
            water += wallWaterBead(vec2(dx-side*0.125,f.y-0.575)*vec2(14.0,56.0))*refill;
            water += wallWaterBead(vec2(dx+side*0.135,f.y-0.315)*vec2(16.0,62.0))*refill;
        }
        float across = dx / mix(0.053,0.016,smoothstep(0.0,0.38,dy));
        float tail = max(0.0,1.0-across*across)*smoothstep(0.0,0.034,dy)
            *(1.0-smoothstep(0.10,0.47,dy))*(1.0-smoothstep(0.83,0.88,f.y))
            *(1.0-smoothstep(0.84,1.0,phase))*smoothstep(0.0,0.06,run);
        water += vec3(0.62*across,0.0,0.28)*tail;
        water *= enabled;
    }

    vec2 fine = p * 9.5;
    vec2 id = floor(fine);
    float h = rainPuddleHash(id+1.77);
    vec2 offset = 0.23+0.54*vec2(h,rainPuddleHash(id-7.4));
    float age = fract(seconds*0.11+rainPuddleHash(id+12.3));
    float life = smoothstep(0.0,0.25,age)*(1.0-smoothstep(0.72,1.0,age));
    float coverage = smoothstep(h,h+0.15,density*1.15);
    vec3 fineBead = wallWaterBead((fract(fine)-offset)*vec2(1.0,0.87)/(0.065+0.070*life));
    return water + fineBead*(0.63*coverage*life*(1.0-smoothstep(0.01,0.25,water.z)));
}

bool glassRainBlocked(vec3 origin, vec3 direction, float reach)
{
    // Static geometry including glass roofs. Ignore players, mobs, and the rain cards themselves.
    rayQueryEXT roof;
    rayQueryInitializeEXT(roof,topLevelAS,gl_RayFlagsOpaqueEXT|gl_RayFlagsTerminateOnFirstHitEXT,
                          0x40u,origin,0.002,direction,reach);
    while(rayQueryProceedEXT(roof)) {}
    return rayQueryGetIntersectionTypeEXT(roof,true)!=gl_RayQueryCommittedIntersectionNoneEXT;
}

vec3 glassRainSlope(vec3 p, vec3 outward, float dist)
{
    float rain = cam.surfacePrecipitation.x;
    float scale = rainWallDripSize();
    float range = min(16.0,min(12.0*sqrt(scale),rainWallDripDistance()));
    if(!rainWallEnabled() || rain<=0.01 || dist>=range || abs(outward.y)>0.01 ||
       rainWallDripDensity()<=0.0 || rainWallDripBumpScale()<=0.0 || rainWallWetnessScale()<=0.0)
        return vec3(0.0);
    vec3 axis = abs(outward.x)>0.998 ? vec3(sign(outward.x),0,0) :
                abs(outward.z)>0.998 ? vec3(0,0,sign(outward.z)) : vec3(0);
    if(dot(axis,axis)<0.5) return vec3(0.0);
    vec3 tangent = abs(axis.x)>0.5 ? vec3(0,0,1) : vec3(1,0,0);
    vec3 up = vec3(0,1,0);
    vec2 uv = vec2(dot(p,tangent),p.y);
    vec3 bead = glassRainField(uv,uintBitsToFloat(cam.padding)*rainWallDripSpeedScale(),
                              rainWallDripDensity(),scale);
    if(bead.z<=0.003) return vec3(0.0);

    vec3 origin = p + axis*0.012;
    // A vanilla pane is recessed 7/16 block. Trace the short approach through
    // the recess before checking the sky, so a solid lintel shields its top
    // but a closed wall or a projecting eave still blocks the rain.
    float inset = 0.5-abs(fract(dot(p,axis))-0.5);
    if(inset > 0.30)
    {
        vec3 approach = axis*inset + up*(inset*1.55);
        if(glassRainBlocked(origin,approach,1.0)) return vec3(0.0);
        origin += approach;
    }
    if(glassRainBlocked(origin,up,rainWallExposureRange())) return vec3(0.0);
    vec3 drop = tangent*bead.x + up*bead.y;
    float strength = 0.064*rain*min(1.0,rainWallWetnessScale())*min(3.0,rainWallDripBumpScale());
    return drop * inversesqrt(max(1.0,dot(drop,drop))) *
        (strength * smoothstep(0.003,0.035,bead.z)*(1.0-smoothstep(0.55*range,range,dist)));
}
#endif

// Bias only the optical normal. Retain the geometric normal for surface offsets.
vec3 glassDetailNormal(vec3 p, vec3 n, vec3 ray, int profile, float dist)
{
    if(profile > 1 || dist >= 16.0) return n;
    vec3 an = abs(n);
    if(max(an.x,max(an.y,an.z)) < 0.998) return n;
    vec3 axis = an.x > 0.99 ? vec3(sign(n.x),0,0) :
                an.y > 0.99 ? vec3(0,sign(n.y),0) : vec3(0,0,sign(n.z));
    vec3 t = abs(axis.x) > 0.5 ? vec3(0,0,1) : vec3(1,0,0);
    vec3 b = abs(axis.y) > 0.5 ? vec3(0,0,1) : vec3(0,1,0);
    vec2 uv = vec2(dot(p,t),dot(p,b));
    vec3 slope = vec3(0);
#if GLASS_EDGE_BEVEL
    vec2 edge = fract(uv)-0.5;
    vec2 band = smoothstep(vec2(0.482),vec2(0.4995),abs(edge));
    if(max(band.x,band.y)>0.0)
    {
        ivec3 cell = ivec3(floor(p-axis*0.012));
        uint adj = 0u;
        // Only bevel exposed edges. Missing voxel pages keep the original normal.
        if(band.x > 0.0 && vptReadSourceVoxel(cell+ivec3(t*sign(edge.x)),adj)
           && (adj & 3u)==0u) slope += t*sign(edge.x)*band.x;
        if(band.y > 0.0 && vptReadSourceVoxel(cell+ivec3(b*sign(edge.y)),adj)
           && (adj & 3u)==0u) slope += b*sign(edge.y)*band.y;
        slope *= 0.18*(1.0-smoothstep(6.0,16.0,dist));
    }
#endif
#if GLASS_WALL_RAIN
    if(axis.y == 0.0) slope += glassRainSlope(p,axis,dist);
#endif
    return normalize(n+slope*smoothstep(0.08,0.32,-dot(n,ray)));
}

// Shade the decorative cube without introducing another optical interface.
// Return pigment density and bubble highlights along the same camera ray.
vec2 glassGelInterior(vec3 hit, vec3 n, vec3 ray, int profile, float dist)
{
    bool honey = profile == 4;
    vec3 cell = floor(hit - n * 0.01);
    vec3 p = hit - cell - 0.5;
    float halfSize = honey ? 7.0/16.0 : 5.0/16.0;
    vec3 dir = mix(vec3(-1.0),vec3(1.0),greaterThanEqual(ray,vec3(0)));
    vec3 inv = 1.0/max(abs(ray),vec3(1e-5));
    vec3 nearT = (-halfSize - dir*p)*inv;
    vec3 farT = (halfSize - dir*p)*inv;
    float enter = max(0.0,max(nearT.x,max(nearT.y,nearT.z)));
    float leave = min(farT.x,min(farT.y,farT.z));
    float chord = max(0.0,leave-enter);
    if(chord <= 0.0) return vec2(0);

    // Soften grazing silhouettes, including the parallel-ray limit.
    vec3 mid = abs(p + ray*(enter+0.5*chord));
    float edge = halfSize - max(mid.x,max(mid.y,mid.z));
    float aa = 0.009 + 0.003*dist;
    float coverage = smoothstep(0.0,aa*2.0,edge);
    vec3 face = abs(p + ray*enter);
    vec3 w = smoothstep(vec3(halfSize-0.045),vec3(halfSize),face);
    float top = -dir.y*w.y/max(dot(w,vec3(1)),0.001);
    float density = (1.0-exp(-2.6*chord))*(honey ? 0.27 : 0.42);
    float light = density*(0.62+0.32*top);

    // One small inclusion per octant. Project onto the ray so the bubbles
    // keep their depth as the eye moves across the block's edges.
    if(dist < 10.0)
    {
        vec2 seed = cell.xy + cell.z*vec2(17,39);
        vec3 scale = vec3(1.0,honey ? 0.72 : 1.0,1.0);
        vec3 axis = normalize(ray*scale);
        float bubbles = 0.0;
        for(int i=0;i<8;++i)
        {
            vec2 k = seed + vec2(3.7,9.3)*float(i+1);
            vec3 octant = vec3(ivec3(i,i>>1,i>>2)&1);
            vec3 jitter = vec3(rainPuddleHash(k),rainPuddleHash(k+5.3),rainPuddleHash(k-9.1));
            vec3 center = (octant-0.5+(jitter-0.5)*0.58)*halfSize;
            vec3 v = (p-center)*scale;
            vec3 radial = v-axis*dot(v,axis);
            float radius = 0.018+0.026*rainPuddleHash(k+73.2);
            float r = length(radial);
            float mask = 1.0-smoothstep(radius-aa,radius+aa,r);
            bubbles += mask*(0.08+0.30*smoothstep(-radius,radius,radial.y));
        }
        bubbles *= 1.0-smoothstep(4.0,10.0,dist);
        light += bubbles;
        density += 0.45*bubbles;
    }
    return vec2(min(density,0.75),light)*coverage*(1.0-smoothstep(12.0,24.0,dist));
}

// Anchored solid inclusions, sampled on a shallow plane inside the first body.
// No frame seed. Fissures use a warped pair of oblique world-space coordinates.
float glassInclusion(vec3 p, int profile, float dist)
{
    vec3 q = p * (profile==2 ? 7.0 : 5.0);
    vec3 cell = floor(q);
    vec2 key = cell.xy+vec2(17.0,39.0)*cell.z;
    vec3 centre = 0.24 + 0.52*vec3(rainPuddleHash(key),rainPuddleHash(key+5.3),rainPuddleHash(key-9.1));
    vec3 v = fract(q)-centre;
    v.y *= profile==4 ? 0.68 : 1.0;
    float bubble = (1.0-smoothstep(0.055,0.152,length(v)))*step(0.69,rainPuddleHash(key+73.2));
    float seam = 0.0;
    if(profile==2)
    {
        vec2 u = vec2(dot(p,vec3(2.4,1.3,-1.8)),dot(p,vec3(-1.7,2.1,2.3)));
        u += 0.18*sin(u.yx*2.1);
        vec2 base = floor(u);
        float first=10.0, second=10.0;
        for(int j=-1;j<=1;++j) for(int i=-1;i<=1;++i)
        {
            vec2 k=base+vec2(i,j);
            vec2 f=k+0.15+0.7*vec2(rainPuddleHash(k),rainPuddleHash(k+17.3))-u;
            float d=dot(f,f);
            second=min(second,max(first,d));
            first=min(first,d);
        }
        seam=(1.0-smoothstep(0.002,0.042,second-first))*
             smoothstep(-0.35,0.6,sin(u.x*1.5+u.y)*cos(u.y*2.2));
    }
    return (0.32*bubble+0.19*seam)*(1.0-smoothstep(3.0,10.0,dist));
}

vec3 glassBackSource(vec3 pos, vec3 dir, vec3 dye, float dist, int profile)
{
    vec3 sun = getTimeDrivenSunDirection();
    float facing = smoothstep(0.3,0.98,dot(dir,sun))*smoothstep(0.0,0.15,sun.y);
    if(facing<=0.0 || dist>=36.0) return vec3(0);
    facing*=sssVolumeFade(pos,sun,uint(profile));
    if(facing<=0.0) return vec3(0);
    rayQueryEXT shadow;
    rayQueryInitializeEXT(shadow,topLevelAS,gl_RayFlagsOpaqueEXT|gl_RayFlagsTerminateOnFirstHitEXT,
                          0x04u,pos,0.005,sun,128.0);
    while(rayQueryProceedEXT(shadow)) {}
    if(rayQueryGetIntersectionTypeEXT(shadow,true)!=gl_RayQueryCommittedIntersectionNoneEXT)
        return vec3(0);
    return mix(dye,vec3(1),0.22)*getTimeDrivenSkyLightColor()*getTimeDrivenSkyLightRadianceScale()*
           (0.19*facing*(1.0-smoothstep(14.0,36.0,dist)));
}

// Bit 0 remains reflection dominance. Bits 1..22 encode optical parameters
// for the post-compose filter. Use a normal float exponent to survive FTZ.
uint glassOpticalFlags(vec3 n, int profile, float roughness, float cosine, float lengthInBody, float dist)
{
    vec2 v = vec2(dot(cam.viewInverse[0].xyz,n),-dot(cam.viewInverse[1].xyz,n));
    float angle = dot(v,v)>1e-8 ? atan(v.y,v.x) : 0.0;
    float fade=1.0-smoothstep(12.0,32.0,dist);
    float rough = profile<2 ? min(roughness,0.12) :
        max(roughness,profile==2 ? 0.43 : (profile==3 ? 0.30 : 0.36));
    return 0x3f800000u | (uint(clamp(profile,0,4))<<1u) |
           (uint(round(clamp(rough*fade,0.0,1.0)*31.0))<<4u) |
           ((uint(round((angle+3.14159265)*10.185916))&63u)<<9u) |
           (uint(round((1.0-cosine)*31.0))<<15u) |
           (uint(round(clamp(lengthInBody*fade*2.0,0.0,7.0)))<<20u);
}
#endif
