// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef ORION_DIFFUSE_GI_FRESNEL_GLSL
#define ORION_DIFFUSE_GI_FRESNEL_GLSL

// Primary diffuse GI only. Use the same dry material roughness for tracing
// and STGI remodulation. Direct lighting and GGX use their own Fresnel.
vec3 primaryDiffuseGiFresnel(vec3 f0, float dryRoughness, float nDotV)
{
    float x = 1.0 - clamp(nDotV, 0.0, 1.0);
    float x2 = x * x;
    vec3 f90 = max(f0, vec3(1.0 - clamp(dryRoughness, 0.0, 1.0)));
    return f0 + (f90 - f0) * (x2 * x2 * x);
}

#endif
