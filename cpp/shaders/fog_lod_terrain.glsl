// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Premultiply by coverage so missing LOD columns fade into the altitude model.
vec4 fogTerrainCell(int i)
{
    uint word = floatBitsToUint(fogLod.depth[65537 + 2*160*160 + 80*80 + i]);
    if(word == 0u) return vec4(0);
    return vec4(float((word>>10u)&511u)-128.0,float(word&1023u)/512.0,
                1.0,float((word>>19u)&1023u)*0.5);
}
vec4 fogTerrainAt(vec2 uv,int level)
{
    int width=level==2 ? 80 : 160;
    ivec2 cell = ivec2(floor(uv));
    if(any(lessThan(cell,ivec2(0))) || any(greaterThan(cell,ivec2(width-2)))) return vec4(0);
    int i = level*160*160+cell.y*width+cell.x;
    vec2 f = fract(uv);
    vec4 v = mix(mix(fogTerrainCell(i),fogTerrainCell(i+1),f.x),
                 mix(fogTerrainCell(i+width),fogTerrainCell(i+width+1),f.x),f.y);
    return v;
}

// Probe centers include the voxel-center half block. Keep the camera
// fraction separate to avoid subtracting two large world positions.
vec4 fogLand(vec2 eye, vec2 dir, float t)
{
    float b=smoothstep(1856.0,2304.0,t);
    float c=smoothstep(3712.0,4480.0,t);
    vec4 v=vec4(0);
    if(b<1.0) v=fogTerrainAt(fract(eye/32.0)+79.484375+dir*(t/32.0),0);
    // A streamed fine tile can be missing below the camera. Fill only
    // missing coverage from the parent, preserving premultiplied heights.
    if(c<1.0 && (b>0.0 || v.z<0.9999)) {
        vec4 coarse=fogTerrainAt(fract(eye/64.0)+79.4921875+dir*(t/64.0),1);
        vec4 filled=v+coarse*(1.0-v.z);
        v=mix(filled,coarse+v*(1.0-coarse.z),b);
    }
    if(c>0.0 || v.z<0.9999) {
        vec4 coarse=fogTerrainAt(fract(eye/256.0)+39.498046875+dir*(t/256.0),2);
        vec4 filled=v+coarse*(1.0-v.z);
        v=mix(filled,coarse+v*(1.0-coarse.z),c);
    }
    v.xyw/=max(v.z,0.001);
    return v;
}

float fogMountainShadow(float ceiling, float above, float confidence, float blend)
{
    if(ceiling<=0.0) return 0.0;
    float penumbra=mix(4.0,9.0,blend);
    return confidence*smoothstep(0.0,penumbra,ceiling)*
        smoothstep(-penumbra,penumbra,ceiling-above);
}
