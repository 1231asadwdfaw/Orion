// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Match rt_k2_mat_resolve.comp and rgen_k1_landing.glsl. For a glass
// handoff the material distance starts at the last interface, not the eye.
// Binding 18 is the existing 64-byte GlassHandoffRecord (one per sample).
struct TcReceiverRay { vec4 origin; vec4 direction; vec4 reflection; vec4 throughput; };
layout(std430, binding = 18, set = 0) readonly buffer TcReceiverRays {
    TcReceiverRay tcReceiverRays[];
};

bool tcReceiverPosition(uvec2 px, uint idx, uint state, vec3 camPos,
                        inout float centerDist, out vec3 worldPos)
{
    const uint glassHandoffBit = 1u << 13u;
    if((state & glassHandoffBit) != 0u)
    {
        // Old backends or mismatched slot counts bind a placeholder.
        // Leave the original direct light intact in that case.
        if((pc.hasNormalAtlas & 512u) == 0u) return false;
        vec4 dir = tcReceiverRays[idx].direction;
        if(!(dir.w > 0.0 && dir.w < 56.0)) return false;
        worldPos = tcReceiverRays[idx].origin.xyz + dir.xyz * centerDist;
        centerDist = dir.w; // Total optical distance for range and fade only.
        return true;
    }

    const vec2 resPx = vec2(float(pc.fullW), float(pc.fullH));
    const vec2 frameJitter = getDLSSFrameJitter(cam.frameCount);
    const vec2 pUv = (vec2(px) + vec2(0.5) + frameJitter) / resPx;
    vec2 pNdc = pUv * 2.0 - 1.0;
    pNdc.y = -pNdc.y;
    const vec4 pTarget = cam.projInverse * vec4(pNdc.x, pNdc.y, 1.0, 1.0);
    const vec3 pViewT = abs(pTarget.w) > 1.0e-6 ? (pTarget.xyz / pTarget.w) : pTarget.xyz;
    const vec3 pRayDirW = normalize((cam.viewInverse * vec4(normalize(pViewT), 0.0)).xyz);
    worldPos = camPos + pRayDirW * centerDist;
    return true;
}
