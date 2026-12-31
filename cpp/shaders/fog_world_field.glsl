// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Fast 3D hash -> [0, 1).
float fogHash31(ivec3 p)
{
    uint h = uint(p.x) * 374761393u + uint(p.y) * 668265263u + uint(p.z) * 2147483647u;
    h = (h ^ (h >> 13u)) * 1274126177u;
    h ^= h >> 16u;
    return float(h & 0x00FFFFFFu) * (1.0 / 16777216.0);
}

// Smooth 3D value noise in [0, 1].
float fogValueNoise3D(vec3 p)
{
    const ivec3 i = ivec3(floor(p));
    vec3 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);

    const float n000 = fogHash31(i + ivec3(0, 0, 0));
    const float n100 = fogHash31(i + ivec3(1, 0, 0));
    const float n010 = fogHash31(i + ivec3(0, 1, 0));
    const float n110 = fogHash31(i + ivec3(1, 1, 0));
    const float n001 = fogHash31(i + ivec3(0, 0, 1));
    const float n101 = fogHash31(i + ivec3(1, 0, 1));
    const float n011 = fogHash31(i + ivec3(0, 1, 1));
    const float n111 = fogHash31(i + ivec3(1, 1, 1));

    const float nx00 = mix(n000, n100, f.x);
    const float nx10 = mix(n010, n110, f.x);
    const float nx01 = mix(n001, n101, f.x);
    const float nx11 = mix(n011, n111, f.x);

    const float nxy0 = mix(nx00, nx10, f.y);
    const float nxy1 = mix(nx01, nx11, f.y);
    return mix(nxy0, nxy1, f.z);
}


vec3 fogWorldDrift(vec2 dir,float speed,float seconds)
{
    vec2 d=dir*(seconds*1.10*max(speed,0.25));
    return vec3(d.x,seconds*0.04,d.y);
}
// Eulerian bank envelope. Weather and local terrain can change its
// density, but no camera position, view distance or frame enters the seed.
float fogBankSeed(vec3 pos)
{
    return fogValueNoise3D(pos/vec3(420.0,110.0,420.0));
}
float fogBankPocket(float seed,float rain,float affinity)
{
    return smoothstep(mix(0.57,0.43,rain),mix(0.80,0.74,rain),seed+0.14*affinity);
}
float fogBankScale(float density,float shape,float rain,float boost,float dawn)
{
    float weather=mix(0.24,1.0,smoothstep(0.0,1.0,rain));
    return weather*mix(0.0020,0.0028,rain)*clamp(density/2.2,0.0,2.0)*
        shape*(1.0+max(boost-1.0,0.0)*0.55*rain)*mix(1.0,dawn,0.45);
}
// x = vertical profile, y = shelter, z = valley, w = broad noise.
// The same covered column feeds near extinction and both far consumers.
vec4 fogBankProfile(vec3 pos,vec4 land,float rain)
{
    float c=smoothstep(0.0,1.0,land.z);
    float above=pos.y-land.x;
    // Concentrate the bank near its floor without thickening the whole column.
    // Dry open water (<=0.48), ridges, missing terrain and full rain keep
    // the original vertical profile. Fade below a filtered floor as well.
    float pool=c*smoothstep(0.72,1.54,land.y)*(1.0-rain);
    float scaleHeight=mix(24.0,48.0,rain)*(1.0-0.24*pool);
    float floorGain=1.0+0.14*pool*smoothstep(-4.0,2.0,above);
    float layer=smoothstep(-20.0,2.0,above)*floorGain*exp(-max(above-4.0,0.0)/scaleHeight);
    float freeAir=smoothstep(24.0,56.0,pos.y)*exp(-max(pos.y-78.0,0.0)/mix(38.0,62.0,rain));
    float h=mix(freeAir,layer*land.y,c);
    return vec4(h,c*clamp(land.y,0.0,1.0),c*smoothstep(0.50,1.40,land.y),
                h>0.001 ? fogBankSeed(pos) : 0.0);
}
float fogBankBody(vec4 profile,vec3 pos,vec3 drift,float rain)
{
    float bank=profile.z*mix(0.55,1.55,profile.w)*mix(1.0,0.28,rain);
    float pocket=fogBankPocket(profile.w,rain,profile.y);
    if(pocket>0.0) {
        // Wind modulates the interior only. A moving detail minimum never
        // erases an entire stationary pocket.
        float flow=fogValueNoise3D((pos+0.5*drift)/vec3(155.0,64.0,155.0));
        bank+=pocket*mix(0.24,0.86,smoothstep(0.27,0.78,flow));
    }
    return profile.x*bank;
}
float fogWorldPocket(vec3 pos,vec3 drift,float rain)
{
    float m=fogValueNoise3D((pos+0.5*drift)/vec3(155.0,64.0,155.0));
    return smoothstep(mix(0.46,0.34,rain),mix(0.78,0.74,rain),m);
}
float fogAirDensity(float raw)
{
    raw=max(raw,0.0);
    return raw/(1.0+0.04*raw);
}
float fogLowAir(float above)
{
    return exp(-max(above,0.0)/56.0);
}
