// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef ORION_RAIN_IMPACTS
#define ORION_RAIN_IMPACTS
// Shared by puddles and both water hit paths. Each event starts with
// a broken crown, then a leading wave and two weaker travelling rings.
float impactSeed(vec2 p)
{
    vec3 q = fract(p.xyx * vec3(0.1031,0.1030,0.0973));
    q += dot(q,q.yzx+33.33);
    return fract((q.x+q.y)*q.z);
}

// Integer fields match Settings.cpp. Strength never contributes to radius.
vec2 rainWavePacket(vec2 xz, float rain, float packedControl, float seconds, bool ground)
{
    uint codes = uint(max(packedControl,0.0));
    float power = codes == 0u ? 1.0 : 0.05*float(ground
        ? ((codes>>13u)&127u) : ((codes>>7u)&63u));
    if(power <= 0.0 || rain <= 0.01) return vec2(0);
    float size = codes == 0u ? 1.0 : clamp(float(codes&127u)*0.05,0.25,4.0);
    vec2 p = xz / (0.54 * size);
    vec2 base = floor(p);
    vec2 sum = vec2(0);
    for(int y=-1; y<=1; ++y)
    for(int x=-1; x<=1; ++x)
    {
        vec2 c = base + vec2(x,y);
        float phase = seconds * 1.28 + impactSeed(c);
        vec2 key = c + mod(floor(phase), 4096.0) * vec2(3.0,7.0);
        if(impactSeed(key+13.2) > rain) continue;
        vec2 center = vec2(impactSeed(key+17.3),impactSeed(key-39.7));
        const float diameterScale = 2.0 / 5.0; // Scale around the impact, preserving spacing and lifetime.
        vec2 d = (p - c - center) / diameterScale;
        float t = fract(phase);
        float r = length(d);
        float front = 0.055 + 0.78*t;
        float lag = front-r;
        if(r < 0.001 || lag < -0.085 || lag > 0.32) continue;
        vec2 dir = d/r;
        float k = lag * 8.0;
        float pulse = sin(6.2831853*k) * (1.0-smoothstep(0.0,2.5,k))
                    * smoothstep(-0.5,0.0,k);
        vec2 twice = vec2(dir.x*dir.x-dir.y*dir.y,2.0*dir.x*dir.y);
        float petals = twice.x*twice.x-twice.y*twice.y;
        float crown = (0.35+petals*petals) * (1.0-smoothstep(0.04,0.23,t))
                    * (1.0-smoothstep(0.0,0.055,abs(lag)));
        sum += dir * (pulse+crown) * smoothstep(0.0,0.055,t)
             * (1.0-smoothstep(0.23,1.0,t));
    }
    return sum * power * sqrt(rain);
}

vec2 rainWavePacket(vec2 xz, float rain, float packedControl, float seconds)
{
    return rainWavePacket(xz,rain,packedControl,seconds,false);
}
#endif
