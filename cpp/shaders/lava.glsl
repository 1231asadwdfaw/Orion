// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef ORION_LAVA_GLSL
#define ORION_LAVA_GLSL

// FluidRendererMixin marker 27 -> Geometry.cpp vertex material 7.
// Use world coordinates so the crust crosses block and section boundaries.
vec2 lavaHash(vec2 cell)
{
    vec3 h = fract(cell.xyx * vec3(0.1031, 0.1030, 0.0973));
    h += dot(h, h.yzx + 33.33);
    return fract((h.xx + h.yz) * h.zy);
}

vec2 lavaNoise(vec2 p)
{
    vec2 i = floor(p);
    vec2 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    return mix(mix(lavaHash(i), lavaHash(i + vec2(1,0)), f.x),
               mix(lavaHash(i + vec2(0,1)), lavaHash(i + 1.0), f.x), f.y) - 0.5;
}

layout(set=0,binding=111) uniform sampler2D lavaFlowMap;

void resolveLava(inout HitPayload result, vec3 pos, vec3 geom, vec3 ray, float dist)
{
    vec3 n = dot(geom,ray) > 0.0 ? -geom : geom;
    bool top = abs(n.y) > 0.5;
    vec3 u = abs(n.x) > 0.5 && !top ? vec3(0,0,1) : vec3(1,0,0);
    vec3 v = top ? vec3(0,0,1) : vec3(0,1,0);
    float t = uintBitsToFloat(cam.padding);
    // A world-space sample keeps adjacent triangles and sloped levels aligned.
    // Advect falling sheets in +Y texture space so features travel downwards.
    vec2 p = top ? pos.xz + vec2(0.044,-0.025)*t
                 : vec2(dot(pos,u)*1.40,pos.y*0.54+0.38*t);
    vec2 uv = p * 0.125;
    float footprint = dist / max(abs(dot(ray,n)),0.28);
    // Offset the fine tile by a larger rotated flow, so distant pools do not
    // repeat the same silhouettes on an eight-block grid.
    vec4 wide = textureLod(lavaFlowMap,mat2(0.37,0.21,-0.21,0.37)*uv+vec2(0.31,0.57),0.0);
    vec4 flow = textureLod(lavaFlowMap,uv+0.09*(wide.gb-0.5),0.0);
    float detail = 1.0-smoothstep(6.0,32.0,footprint);
    float body = mix(flow.a,flow.r,detail) + 0.46*(wide.a-0.5);
    float crust = 1.0-smoothstep(0.25,0.44,body);
    // Bounded nonlinear response: a thin glowing filament at the molten
    // front, with dark cooling material behind it. No singular HDR values.
    float filament = 1.0-smoothstep(0.012,0.115,abs(body-0.685));
    float molten = 0.12 + 0.68*body*body + 0.37*filament*detail;
    float heat = mix(0.46,molten,1.0-smoothstep(45.0,130.0,footprint));
    heat = mix(heat,0.07+0.12*flow.r,crust*detail);
    heat = clamp(heat,0.0,1.0);
    vec2 slope = (flow.gb-0.5)*detail + (wide.gb-0.5)*0.23;
    vec3 tilt = u * slope.x + v * slope.y;
    tilt -= n * dot(n,tilt);
    result.normal = normalize(n + tilt * min(0.21, -dot(n,ray) * 0.6));
    result.hitDistance = dist;
    result.parallaxRayTravel = 0.0;
    result.pomSelfShadow = 1.0;
    result.pomMicroOcclusion = 1.0;
    result.glassAlpha = 1.0;
    result.state = makeHitState(getRayPurpose(result.state), RT_HIT_OPAQUE,
                                RT_WATER_NONE, false, false, 0u);
    result.roughness = mix(0.86,0.36,heat);
    result.f0Metal = 0.035;
    // Keep diffuse reflectance low: emission carries the colour even under
    // direct sun. Reserve yellow for the narrowest incandescent openings.
    result.albedoPacked = packAlbedoUnorm(mix(vec3(0.023,0.012,0.011),
                                              vec3(0.155,0.028,0.005),heat));
    vec3 glow = mix(vec3(0.009,0.001,0.0004),vec3(0.87,0.042,0.001),
                    smoothstep(0.055,0.52,heat));
    glow += vec3(1.55,0.32,0.006)*smoothstep(0.43,0.85,heat);
    glow += vec3(0.85,0.53,0.052)*smoothstep(0.78,1.0,heat);
    result.emission = glow;
}
#endif
