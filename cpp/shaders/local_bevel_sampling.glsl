// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef ORION_LOCAL_BEVEL_SAMPLING
#define ORION_LOCAL_BEVEL_SAMPLING
// A normal-mapped bevel may be only one texel wide. The geometric normal
// alone cannot distinguish it from the flat face when reusing visibility.
bool localRoughMetalBevel(float metallic, float roughness, vec3 N, vec3 face)
{
    return metallic > 0.5 && roughness > 0.05 && roughness < 0.65 &&
           dot(face, face) > 0.25 && dot(N, face) < 0.97;
}
const float LOCAL_BEVEL_REUSE_RADIUS = 0.03125;

// Reflect the two in-plane coordinates only. Both proposals must stay on
// the selected face of the same lamp, including at negative world positions.
vec3 localOppositeFaceSample(vec3 samplePos, int faceAxis)
{
    vec3 result = floor(samplePos) + (1.0 - fract(samplePos));
    result[faceAxis] = samplePos[faceAxis];
    return result;
}
#endif
