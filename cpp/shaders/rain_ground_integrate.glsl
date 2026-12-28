// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Cross-fade the air at neighboring floor heights, not the floor itself.
// A roof or cliff must not pull a second mist layer into the current column.
vec4 rainStepOffsets(vec2 xz, float floorY, out vec4 weights, out float edgeDistance)
{
    vec2 p = xz - 0.5;
    ivec2 base = ivec2(floor(p));
    vec2 uv = fract(p);
    vec2 f = smoothstep(vec2(0.0), vec2(1.0), uv);
    weights = vec4(1.0-f.x, f.x, 1.0-f.x, f.x)
            * vec4(1.0-f.y, 1.0-f.y, f.y, f.y);
    vec4 offsets = vec4(rainFloor(base), rainFloor(base+ivec2(1,0)),
                        rainFloor(base+ivec2(0,1)), rainFloor(base+ivec2(1))) - floorY;
    // Substituting the current floor alone extends full density to the exact
    // canopy/roof boundary. Measure distance to the nearest rejected square
    // with the same four taps. Euclidean distance rounds exposed corners.
    bvec4 blocked = greaterThan(abs(offsets),vec4(1.25));
    edgeDistance = 0.5;
    if(any(blocked)) {
        vec2 lo = max(uv - 0.5, vec2(0.0));
        vec2 hi = max(0.5 - uv, vec2(0.0));
        vec4 dx = vec4(lo.x,hi.x,lo.x,hi.x);
        vec4 dz = vec4(lo.y,lo.y,hi.y,hi.y);
        vec4 d2 = mix(vec4(0.25),dx*dx+dz*dz,blocked);
        edgeDistance = sqrt(min(min(d2.x,d2.y),min(d2.z,d2.w)));
    }
    return mix(offsets, vec4(0.0), blocked);
}

// Integrate one world-space column at a time. A moving foreground pixel
// clips only its own ray, never the sample positions of neighbouring rays.
float rainGroundTau(int bank, vec3 eye, vec3 dir, float begin, float end,
                    float time, vec2 wind)
{
    float limit = min(end,16.0);
    if (limit <= begin) return 0.0;
    vec2 origin = rainOrigin(bank);
    vec2 local = eye.xz-origin;
    vec2 p = local+dir.xz*begin;
    ivec2 cell = ivec2(floor(p));
    ivec2 stepCell = ivec2(sign(dir.xz));
    vec2 stride = 1.0/max(abs(dir.xz),vec2(1e-7));
    vec2 next = begin + mix(fract(p),1.0-fract(p),greaterThanEqual(dir.xz,vec2(0)))*stride;
    float t = begin, tau = 0.0;
    // A 16-block ray crosses at most ceil(16*sqrt(2))+2 columns.
    for(int i=0; i<26 && t<limit; ++i) {
        float t1 = min(limit,min(next.x,next.y));
        if(t1>t && all(greaterThanEqual(cell,ivec2(0))) && all(lessThan(cell,ivec2(32)))) {
            float floorY = rainFloor(cell);
            float h0 = eye.y-floorY+dir.y*t;
            float h1 = eye.y-floorY+dir.y*t1;
            // Include a higher neighbor's full tail (1.25 + 1.04 + 0.38).
            const float upper = 2.67;
            const float lower = -0.16;
            if(min(h0,h1)<upper && max(h0,h1)>lower) {
                // A continuous quadrature rule, including almost vertical rays.
                float lo = t, hi = t1;
                if(abs(dir.y)>1e-5) {
                    float a = (lower-h0)/dir.y;
                    float b = (upper-h0)/dir.y;
                    lo = max(lo,t+min(a,b));
                    hi = min(hi,t+max(a,b));
                }
                float dt = max(0.0,hi-lo);
                // Keep the sample spacing bounded for steep downward views.
                int count = max(2, int(ceil(dt*abs(dir.y)*3.0)));
                float invCount = 1.0/float(count);
                for(int j=0; j<count; ++j) {
                    float u = (float(j)+0.5)*invCount;
                    float d = lo+dt*u;
                    vec2 xz = local+dir.xz*d;
                    vec4 weights;
                    float edgeDistance;
                    vec4 heights = vec4(h0+dir.y*(d-t)) - rainStepOffsets(xz,floorY,weights,edgeDistance);
                    if(all(greaterThanEqual(heights,vec4(1.42)))) continue;
                    vec4 flow = rainSample(bank,xz*4.0-0.5);
                    vec2 q = origin+xz-wind*time-0.21*flow.xy;
                    float h = dot(heights,weights);
                    float swell = sin(dot(q,vec2(1.91,0.77))+time*0.51);
                    float roll = cos(dot(q,vec2(-1.37,2.63))+swell+h*2.4-time*1.15);
                    float body = 0.5+0.27*swell+0.23*roll;
                    float top = min(1.04,0.50+0.48*body+0.18*flow.w);
                    vec4 layers = smoothstep(-0.16,0.16,heights)
                                * (1.0-smoothstep(top-0.38,top+0.38,heights));
                    // Fade on the exposed side only. Existing moving rolls vary
                    // the width without changing open ground or one-block steps.
                    float feather = smoothstep(0.0, mix(0.50,0.36,body), edgeDistance);
                    float layer = dot(weights,layers) * feather;
                    float gain = 1.0+0.85*(1.0-smoothstep(1.5,8.0,d));
                    float fade = 1.0-smoothstep(10.0,15.0,d);
                    tau += invCount*dt*layer*fade*flow.z*(0.060+0.106*body)*gain*(1.0+0.3*flow.w);
                }
            }
        }
        bvec2 crossEdge = lessThanEqual(next,next.yx);
        cell += mix(ivec2(0),stepCell,crossEdge);
        next += mix(vec2(0.0),stride,crossEdge);
        t = t1;
    }
    return tau;
}
