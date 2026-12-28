// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef ORION_LOD_FAR_LIGHT_GLSL
#define ORION_LOD_FAR_LIGHT_GLSL

// Complement the Brick cache fade, then account for progressively coarser
// light footprints. These are artistic gains, applied before atmospheric loss.
float lodFarLightWeight(float d, float night)
{
    return night * (0.60 * smoothstep(1800.0, 2600.0, d)
                  + 0.40 * smoothstep(2600.0, 4096.0, d)
                  + 0.25 * smoothstep(4096.0, 8192.0, d));
}

// Limit the additional peak, scaling RGB together to preserve light colour.
// Zero input always stays zero. Apply separately to the two sides of the
// emissive prefilter blend, never twice to the composited pixel.
vec3 lodLiftFarLight(vec3 light, float weight, float shoulder)
{
    float peak = max(light.r, max(light.g, light.b));
    return light * (1.0 + weight * shoulder / (shoulder + max(peak, 0.0)));
}

#endif
