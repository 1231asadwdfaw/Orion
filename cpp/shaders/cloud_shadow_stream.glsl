// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef ORION_CLOUD_SHADOW_STREAM
#define ORION_CLOUD_SHADOW_STREAM

// Shared by the view march and neural feature pass. Tier 1 stores lower
// slices in the incoming B basis and upper slices in A until the swap.
vec2 cloudStreamUv(vec2 pos, vec4 basis, vec2 right)
{
    vec2 delta = pos - basis.xy;
    float z = dot(delta, basis.zw);
    if (z < 0.0) return vec2(-1.0);
    return vec2(0.5 + dot(delta,right) / (2.22*z + 1000.0),
                log(1.0 + z*0.001) / 3.5);
}

// Return the encoded value so a two-slice blend is identical to hardware
// trilinear filtering when both bases coincide. Negative means cache miss.
float cloudStreamSlice(vec2 pos, float height, vec2 uv)
{
    vec2 edge = min(uv, 1.0-uv);
    // Two texels of overlap avoid a hard resolution switch during yaw.
    float weight = smoothstep(0.0, 2.0, min(edge.x*512.0, edge.y*640.0));
    if (weight >= 1.0)
        return textureLod(cloudShadowTier1Tex, vec3(uv,height), 0.0).r;

    vec2 rel = abs(pos - v10Shadow.basisB1.zw);
    if (v10Shadow.flags.y > 0.5 && max(rel.x,rel.y) < 35500.0) {
        float ring = textureLod(cloudShadowTier2Tex, vec3(pos/72000.0,height), 0.0).r;
        if (weight <= 0.0) return ring;
        return mix(ring,textureLod(cloudShadowTier1Tex,vec3(uv,height),0.0).r,weight);
    }
    return weight > 0.0 ? textureLod(cloudShadowTier1Tex,vec3(uv,height),0.0).r : -1.0;
}

float cloudStreamDensity(vec2 pos, float height)
{
    float depth = v10Shadow.flags.z;
    float split = v10Shadow.basisA1.z;
    float offset = height * depth - split;
    float value;
    if (v10Shadow.basisA1.w < 0.5) {
        value = cloudStreamSlice(pos,height,vec2(-1.0));
    } else if (split <= 0.0 || split >= depth || offset >= 0.5) {
        value = cloudStreamSlice(pos,height,cloudStreamUv(pos,v10Shadow.basisA0,v10Shadow.basisA1.xy));
    } else if (offset <= -0.5) {
        value = cloudStreamSlice(pos,height,cloudStreamUv(pos,v10Shadow.basisB0,v10Shadow.basisB1.xy));
    } else {
        // Exactly one footprint straddles the moving split. Project each
        // texel centre separately, never filter across unrelated world cells.
        float below = cloudStreamSlice(pos,(split-0.5)/depth,cloudStreamUv(pos,v10Shadow.basisB0,v10Shadow.basisB1.xy));
        float above = cloudStreamSlice(pos,(split+0.5)/depth,cloudStreamUv(pos,v10Shadow.basisA0,v10Shadow.basisA1.xy));
        if (min(below,above) < 0.0) return -1.0;
        value = mix(below,above,offset+0.5);
    }
    if (value < 0.0) return -1.0;
    return (exp2(value / 0.2771) - 1.0) / 350.0;
}
#endif
