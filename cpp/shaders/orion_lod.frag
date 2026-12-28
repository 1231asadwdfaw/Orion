#version 460
// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef ORION_LOD_FRAG_R3_OPT
#define ORION_LOD_FRAG_R3_OPT 1
#endif
#ifdef ORION_LOD_SOLID_NO_DISCARD
layout(early_fragment_tests) in;
#endif

// ============================================================================
// Orion Built-in Far-Field LOD Rasterizer - Fragment Shader (Phase 1)
//
// 1. Per-chunk exact vanilla cutout using 128x128 R8UI chunkOccupancyMask.
// 2. Per-mip tile bounds for atlas filtering, blending to Mip4 at 220-480m.
// 3. Outputs G-buffer 100% compatible with rgen_main_body.glsl mode=16.
// ============================================================================

layout(set = 0, binding = 2) uniform sampler2D lodBlockAtlas;
layout(set = 0, binding = 3) uniform usampler2D chunkOccupancyMask;

layout(push_constant) uniform OrionLodPush
{
    vec4 jitterAndMeta;  // xy = DLSS Halton jitter in Vulkan NDC, z = uintBitsToFloat(hasAtlas), w = pad
    ivec4 maskCenterPad; // xy = maskCenterChunkXZ, zw = pad
} pc;

layout(location = 0) in vec2 vLocalUv;
layout(location = 1) in vec3 vWorldPos;
layout(location = 2) in vec3 vRelPos;
layout(location = 3) flat in vec3 vNormal;
layout(location = 4) flat in vec3 vTint;
layout(location = 5) flat in float vSkyAo;
layout(location = 6) flat in uint vAtlasTileId;
layout(location = 7) flat in uint vMatId;
layout(location = 8) flat in float vAux;

layout(location = 0) out vec4 outColorAo;
layout(location = 1) out vec4 outNormalMat;
layout(location = 2) out float outLinearDist;

vec2 orionEncodeOctNormal(vec3 n)
{
    float sum = abs(n.x) + abs(n.y) + abs(n.z);
    vec2 p = sum > 1.0e-6 ? n.xy / sum : vec2(0.0);
    if (n.z < 0.0)
    {
        p = (1.0 - abs(p.yx)) * vec2(p.x >= 0.0 ? 1.0 : -1.0, p.y >= 0.0 ? 1.0 : -1.0);
    }
    return clamp(p * 0.5 + 0.5, 0.0, 1.0);
}

// The voxel mesher omits short plants. Approximate their ground cover in
// world space so merged quads and different LOD levels share the same pattern.
float grassCoverNoise(vec2 p)
{
    vec2 cell = floor(p);
    vec2 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    uvec4 x = uvec4(ivec4(int(cell.x)) + ivec4(0, 1, 0, 1));
    uvec4 z = uvec4(ivec4(int(cell.y)) + ivec4(0, 0, 1, 1));
    uvec4 h = x * 374761393u + z * 668265263u;
    h = (h ^ (h >> 13u)) * 1274126177u;
    vec4 v = vec4(h >> 16u) * (1.0 / 65535.0);
    vec2 row = mix(v.xz, v.yw, f.x);
    return mix(row.x, row.y, f.y);
}

// Clamp each bilinear footprint independently. At mip 4 the only safe
// coordinate is the tile center. A shared coarse clamp would blur mip 3.
vec4 sampleLodTile(vec2 origin, vec2 dx, vec2 dy)
{
    const float tileSize = 1.0 / 64.0;
    const float texelScale = 16.0 * 0.60;
    float rho2 = max(dot(dx, dx), dot(dy, dy)) * (texelScale * texelScale);
    float lod = 0.5 * log2(clamp(rho2, 1.0, 256.0));
    float level = floor(lod);
    vec2 uv = fract(vLocalUv);
    float inset = exp2(level) * (0.5 / 16.0);
    vec2 fine = clamp(uv, vec2(inset), vec2(1.0 - inset));
    vec4 a = textureLod(lodBlockAtlas, origin + fine * tileSize, level);
    if (lod == level)
        return a;
    inset *= 2.0;
    vec2 coarse = clamp(uv, vec2(inset), vec2(1.0 - inset));
    vec4 b = textureLod(lodBlockAtlas, origin + coarse * tileSize, level + 1.0);
    return mix(a, b, lod - level);
}

void main()
{
    // Evaluate continuous derivatives before divergent discard and distance tests.
    vec2 tileDx = dFdx(vLocalUv);
    vec2 tileDy = dFdy(vLocalUv);
    vec2 footprint = fwidth(vWorldPos.xz);
#ifndef ORION_LOD_SOLID_NO_DISCARD
    // 1. 精确逐区块原版视距裁剪 + 0.25 格接缝垫片（防 Halton 抖动闪露天空，绝不引发 Z-fighting）
    vec3 samplePos = vWorldPos - vNormal * 0.02;
    ivec2 chunkPos = ivec2(floor(samplePos.xz * (1.0 / 16.0)));
    ivec2 maskCenter = pc.maskCenterPad.xy;
    ivec2 relChunk = chunkPos - maskCenter;
    if (abs(relChunk.x) <= 63 && abs(relChunk.y) <= 63)
    {
        uint occ = texelFetch(chunkOccupancyMask, ivec2(chunkPos.x & 127, chunkPos.y & 127), 0).r;
        if (occ != 0u)
        {
            vec2 localInChunk = samplePos.xz - vec2(chunkPos * 16);
            bool keepSeamGasket = false;
            if (localInChunk.x < 0.10 && abs(relChunk.x - 1) <= 63)
            {
                keepSeamGasket = texelFetch(chunkOccupancyMask, ivec2((chunkPos.x - 1) & 127, chunkPos.y & 127), 0).r == 0u;
            }
            else if (localInChunk.x > 15.90 && abs(relChunk.x + 1) <= 63)
            {
                keepSeamGasket = texelFetch(chunkOccupancyMask, ivec2((chunkPos.x + 1) & 127, chunkPos.y & 127), 0).r == 0u;
            }
            if (!keepSeamGasket && localInChunk.y < 0.10 && abs(relChunk.y - 1) <= 63)
            {
                keepSeamGasket = texelFetch(chunkOccupancyMask, ivec2(chunkPos.x & 127, (chunkPos.y - 1) & 127), 0).r == 0u;
            }
            else if (!keepSeamGasket && localInChunk.y > 15.90 && abs(relChunk.y + 1) <= 63)
            {
                keepSeamGasket = texelFetch(chunkOccupancyMask, ivec2(chunkPos.x & 127, (chunkPos.y + 1) & 127), 0).r == 0u;
            }
            if (!keepSeamGasket)
            {
                discard;
            }
        }
    }
#endif

    float linearDist = max(length(vRelPos), 0.5);

    // 2. 真实资源包纹理平铺，220~480m 平滑退化至 Mip4
    const float TILE_UV_SIZE = 1.0 / 64.0;
    vec3 albedo = vTint;

    if (vAtlasTileId < 4095u && floatBitsToUint(pc.jitterAndMeta.z) != 0u)
    {
        vec2 tileGrid = vec2(float(vAtlasTileId & 63u), float(vAtlasTileId >> 6u));
        vec2 tileOrigin = tileGrid * TILE_UV_SIZE;
#if ORION_LOD_FRAG_R3_OPT
        vec4 texSample;
        if (linearDist < 480.0)
        {
            vec4 texDetail = sampleLodTile(tileOrigin, tileDx, tileDy);
#ifndef ORION_LOD_SOLID_NO_DISCARD
            if (vMatId == 2u && linearDist < 220.0 && texDetail.a < 0.20)
            {
                discard;
            }
#endif

            if (linearDist <= 220.0)
            {
                texSample = texDetail;
            }
            else
            {
                vec4 texMacro = textureLod(lodBlockAtlas, tileOrigin + vec2(0.5 * TILE_UV_SIZE), 4.0);
                float macroBlend = smoothstep(220.0, 480.0, linearDist);
                texSample = mix(texDetail, texMacro, macroBlend);
            }
        }
        else
        {
            texSample = textureLod(lodBlockAtlas, tileOrigin + vec2(0.5 * TILE_UV_SIZE), 4.0);
        }
#else
        vec4 texMacro = textureLod(lodBlockAtlas, tileOrigin + vec2(0.5 * TILE_UV_SIZE), 4.0);
        vec4 texSample = texMacro;
        if (linearDist < 480.0)
        {
            vec4 texDetail = sampleLodTile(tileOrigin, tileDx, tileDy);
#ifndef ORION_LOD_SOLID_NO_DISCARD
            if (vMatId == 2u && linearDist < 220.0 && texDetail.a < 0.20)
            {
                discard;
            }
#endif

            float macroBlend = smoothstep(220.0, 480.0, linearDist);
            texSample = mix(texDetail, texMacro, macroBlend);
        }
#endif

        if (vMatId == 0u && abs(vNormal.y) < 0.5)
        {
            float overlayMask = clamp(1.0 - texSample.a, 0.0, 1.0);
            albedo = texSample.rgb * mix(vec3(1.0), vTint, overlayMask);
        }
        else
        {
            albedo = texSample.rgb * vTint;
        }

        // In the atlas path only grass has a biome tint on opaque top faces.
        if (vMatId == 0u && vNormal.y > 0.5 && any(lessThan(vTint, vec3(0.99)))
            && linearDist < 480.0)
        {
            float span = max(footprint.x, footprint.y);
            float patchWeight = 1.0 - smoothstep(0.8, 2.8, span);
            float tuftWeight = 1.0 - smoothstep(0.16, 0.65, span);
            float cover = mix(0.5, grassCoverNoise(vWorldPos.xz * 0.32), patchWeight);
            if (tuftWeight > 0.0)
                cover += (grassCoverNoise(vWorldPos.xz * 1.55) - 0.5) * tuftWeight;
            float shade = smoothstep(0.30, 0.80, cover);
            albedo *= 1.0 - 0.24 * shade * (1.0 - smoothstep(220.0, 480.0, linearDist));
        }
    }

    // 3. 输出兼容既有 G-Buffer（Gamma UNORM 空间）
    outColorAo = vec4(albedo, vSkyAo);
    float matEncoded = float(min(vMatId, 4u)) * (64.0 / 255.0);
    float auxEncoded = vAux;
    outNormalMat = vec4(orionEncodeOctNormal(vNormal), matEncoded, auxEncoded);
    outLinearDist = linearDist;
}
