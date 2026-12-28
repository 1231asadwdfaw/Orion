// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Sun-normalized incident lighting, independent of the camera direction.
// Two banks, each with two world-aligned cascades. One writer per cell.
// R = direct transmittance, G = broad transport. Negative R means unfilled.
layout(std430, set=0, binding=41) buffer WorldFogCache {
    ivec4 origins[4];
    vec4 sky[2];
    uint cells[];
} wc;

const ivec3 WC_SIZE = ivec3(48,24,48);
const int WC_COUNT = 55296;
vec3 wcStep(int level) {
    return level == 0 ? vec3(2.5,5.0,2.5) : vec3(10.0,20.0,10.0);
}
int wcOffset(ivec3 p) { return p.x + 48*(p.y + 24*p.z); }
bool wcInside(ivec3 p) { return all(lessThan(uvec3(p),uvec3(WC_SIZE))); }

float wcTransport(int at, float fallback) {
    vec2 v = unpackHalf2x16(wc.cells[at]);
    return v.x < 0.0 ? fallback : mix(v.x,v.y,0.36);
}

void updateWorldFog(ivec3 id) {
    int level = id.z / 48;
    id.z -= 48*level;
    int bank = int(cam.frameCount & 1u);
    int slot = bank*2+level;
    int prev = slot ^ 2;
    vec3 eye = cam.viewInverse[3].xyz;
    vec3 pitch = wcStep(level);
    ivec3 origin = ivec3(floor(eye/pitch)) - WC_SIZE/2;
    ivec3 key = origin + id;
    vec3 sun = sunDirection();
    float rain = clamp(cam.weatherParams.x,0.0,1.0);
    if (all(equal(id,ivec3(0)))) {
        wc.origins[slot] = ivec4(origin,int(cam.frameCount));
        if (level==0) wc.sky[bank] = vec4(sun,rain);
    }
    vec2 val = vec2(-1.0,0.0);
    int at = 0;
    ivec3 p = ivec3(-1);
    if (pc.params.z > 0.5) {
        ivec4 old = wc.origins[prev];
        vec4 weather = wc.sky[bank^1];
        p = key - old.xyz;
        if (uint(old.w)+1u == cam.frameCount && wcInside(p) &&
            dot(weather.xyz,sun)>0.9999 && abs(weather.w-rain)<0.12) {
            at = prev*WC_COUNT + wcOffset(p);
            val = unpackHalf2x16(wc.cells[at]);
        }
    }
    // The phase is tied to the world cell, including across negative coordinates.
    uint phase = (uint(key.x) + 3u*uint(key.y) + 5u*uint(key.z)) & 7u;
    if (phase == (cam.frameCount & 7u)) {
        vec3 pos = (vec3(key)+0.5)*pitch;
        vec3 rel = pos-eye;
        float exposure = fogLodVisibility(rel,sun);
        if (exposure > 0.0) {
            float coupling = clamp(cam.cloudProfileParams.w,0.0,2.0);
            exposure *= fogSampleCloudInfo(pos,eye,sun,coupling).x;
            if (exposure > 0.001)
                exposure *= fogTraceVisibility(pos,sun,FOG_SUN_RAY_MAX_DIST);
        }
        exposure = clamp(exposure,0.0,1.0);
        if (val.x<0.0) val=vec2(exposure);
        else val.x=mix(val.x,exposure,abs(val.x-exposure)>0.35 ? 1.0 : 0.65);
    }
    // A bounded six-neighbour diffusion step, previous bank only. The current
    // froxel still resolves its own geometric occlusion and directional phase.
    if (val.x>=0.0 && at>0 && all(greaterThan(p,ivec3(0))) && all(lessThan(p,WC_SIZE-1))) {
        float d = val.x;
        float incoming = (wcTransport(at-1,d)+wcTransport(at+1,d)
                         +wcTransport(at-48,d)+wcTransport(at+48,d)
                         +wcTransport(at-1152,d)+wcTransport(at+1152,d))/6.0;
        val.y=mix(val.y,incoming,0.50);
    }
    wc.cells[slot*WC_COUNT+wcOffset(id)]=packHalf2x16(val);
}

vec2 wcRead(int i,vec2 fallback) {
    vec2 v=unpackHalf2x16(wc.cells[i]);
    return v.x<0.0 ? fallback : v;
}
vec2 wcPlane(int i,vec2 f,vec2 fallback) {
    return mix(mix(wcRead(i,fallback),wcRead(i+1,fallback),f.x),
               mix(wcRead(i+48,fallback),wcRead(i+49,fallback),f.x),f.y);
}
vec2 wcSample(vec3 pos,int level,vec2 fallback) {
    int slot=int(cam.frameCount&1u)*2+level;
    vec3 local=pos/wcStep(level)-vec3(wc.origins[slot].xyz)-0.5;
    ivec3 p=ivec3(floor(local));
    if(any(greaterThanEqual(uvec3(p),uvec3(WC_SIZE-1)))) return fallback;
    int i=slot*WC_COUNT+wcOffset(p);
    vec3 f=fract(local);
    return mix(wcPlane(i,f.xy,fallback),wcPlane(i+1152,f.xy,fallback),f.z);
}
vec2 worldFogLight(vec3 pos,float dist,float current) {
    vec2 fallback=vec2(current);
    if(dist<=40.0) return wcSample(pos,0,fallback);
    vec2 farLight=wcSample(pos,1,fallback);
    if(dist>=50.0) return farLight;
    return mix(wcSample(pos,0,fallback),farLight,smoothstep(40.0,50.0,dist));
}
