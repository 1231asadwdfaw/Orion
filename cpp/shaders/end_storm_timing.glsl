// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef ORION_END_STORM_TIMING
#define ORION_END_STORM_TIMING
// BakeIceGiant.storm centers, radii and aspect ratios. The active
// original seven collars are disjoint in longitude.
vec4 iceStorm(float x)
{
    if(x<1985.) {
        if(x<915.) return vec4(610,1040,99,1.67);
        return x<1510. ? vec4(1220,1195,46,1.45) : vec4(1800,870,62,1.36);
    }
    if(x<2935.) return x<2390. ? vec4(2170,1140,78,1.58) : vec4(2610,1300,92,1.76);
    return x<3560. ? vec4(3260,1178,58,1.27) : vec4(3860,905,86,1.74);
}

vec4 iceSystem(vec2 texel)
{
    // Large systems share longitude with older storms at other latitudes.
    vec4 giant=texel.x<1875. ? (texel.x<810. ? vec4(260,1290,136,1.46)
                                             : vec4(1360,900,132,1.32))
                            : (texel.x<2765. ? vec4(2390,810,141,1.54)
                                             : vec4(3140,858,152,1.41));
    vec2 g=(texel-giant.xy)/giant.z;
    g.y=g.y*giant.w+.12*g.x;
    return dot(g,g)<3.24 ? giant : iceStorm(texel.x);
}

vec2 iceLocal(vec2 uv,vec4 cell)
{
    vec2 q=(uv*vec2(4096,2048)-cell.xy)/cell.z;
    return vec2(q.x,q.y*cell.w+.12*q.x);
}

// Signed spin follows the circulation baked by BakeIceGiant.storm.
// The two spiral modes drift relative to each other over a weather cycle.
float iceSpin(float x)
{
    return (x==610. || x==1360. || x==2170. || x==3140. || x==3860.) ? 1. : -1.;
}

float iceSparkHash(float id)
{
    float h=fract(id*.1031);
    h*=h+33.33;
    return fract(h*(h+h));
}

// Use one clock and one quiet-slot test for visible lightning and ground light.
vec3 iceBurstTiming(float longitude,float t)
{
    float tick=t/1.6+fract(longitude*.0137);
    float key=mod(floor(tick),3000.)+longitude*3.;
    float strength=iceSparkHash(key+19.)<.35 ? 0. : .59+.49*iceSparkHash(key+11.);
    return vec3(key,fract(tick)*1.6,strength);
}
#endif
