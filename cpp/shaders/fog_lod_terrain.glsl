// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Premultiply by coverage so missing LOD columns fade into the altitude model.
vec4 fogTerrainCell(int i)
{
    uint word = floatBitsToUint(fogLod.depth[65537 + 2*160*160 + i]);
    if(word == 0u) return vec4(0);
    return vec4(float((word>>10u)&511u)-128.0,float(word&1023u)/512.0,
                1.0,float((word>>19u)&1023u)*0.5);
}
vec4 fogTerrainAt(vec2 uv,int level)
{
    ivec2 cell = ivec2(floor(uv));
    if(any(lessThan(cell,ivec2(0))) || any(greaterThan(cell,ivec2(158)))) return vec4(0);
    int i = level*160*160+cell.y*160+cell.x;
    vec2 f = fract(uv);
    vec4 v = mix(mix(fogTerrainCell(i),fogTerrainCell(i+1),f.x),
                 mix(fogTerrainCell(i+160),fogTerrainCell(i+161),f.x),f.y);
    return v;
}

float fogMountainShadow(float ceiling, float above, float confidence, float blend)
{
    if(ceiling<=0.0) return 0.0;
    float penumbra=mix(4.0,9.0,blend);
    return confidence*smoothstep(0.0,penumbra,ceiling)*
        smoothstep(-penumbra,penumbra,ceiling-above);
}
