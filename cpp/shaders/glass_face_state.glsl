// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Primary glass hits have no LabPBR B flag. Their output state can use
// bits 24..26 for the geometric face while payload.normal carries shading.
// Zero preserves the original normal for slopes and untextured surfaces.
uint glassFaceCode(vec3 n)
{
    if(abs(n.x) > 0.999999) return n.x > 0.0 ? 1u : 2u;
    if(abs(n.y) > 0.999999) return n.y > 0.0 ? 3u : 4u;
    if(abs(n.z) > 0.999999) return n.z > 0.0 ? 5u : 6u;
    return 0u;
}

vec3 glassFaceNormal(uint state, vec3 fallback)
{
    uint code = (state >> 24u) & 7u;
    if(code == 0u || code > 6u) return fallback;
    vec3 n = vec3(0.0);
    n[(code - 1u) / 2u] = (code & 1u) != 0u ? 1.0 : -1.0;
    return n;
}
