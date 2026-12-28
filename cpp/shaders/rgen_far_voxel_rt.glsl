// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef RGEN_FAR_VOXEL_RT_GLSL
#define RGEN_FAR_VOXEL_RT_GLSL

// ============================================================================
// Orion Far-Field Voxel RT (Phase 2): 主 RT 共享无栈 Bitmask DDA 头文件
//
// 接入点（编译期总开关 ORION_FAR_VOXEL_RT_PHASE2=1）：
//   1. K2-Loc-Glossy / K2-Water（rgen_glossy.glsl）：近场反射 miss 后命中 4km 真远景山体/森林/建筑；
//   2. K2-SunB（rgen_main_body.glsl）：近场太阳阴影射线未遮挡时补测远山长距离投射阴影；
//   3. K2-I-Trace / SHaRC（rgen_main_body.glsl）：GI 漫反射弹射 miss 后命中远景地形/灯火反弹；
//   4. 远景水体（rgen_main_body.glsl mode=16）：用硬件 farLodTlas 真反射替代粗糙屏幕空间 SSR。
//
// 铁律：严格零局部数组（fnArr=0, prArr=0），防 Local Memory Spill。
// ============================================================================

#ifndef ORION_FAR_VOXEL_RT_PHASE2
#define ORION_FAR_VOXEL_RT_PHASE2 1
#endif

#if ORION_FAR_VOXEL_RT_PHASE2

#ifndef ORION_VOXY_LOD_ATLAS_DEFINED
#define ORION_VOXY_LOD_ATLAS_DEFINED
layout(binding = 45, set = 0) uniform sampler2D voxyLodAtlas;
#endif

layout(set = 0, binding = 112) uniform accelerationStructureEXT farLodTlas;

struct FarLodRegionMetaRt
{
    int originWorldX;
    int originWorldY;
    int originWorldZ;
    uint brickBaseIndex;
    uint lodLevel;
    uint brickCount;
    uint pad0;
    uint pad1;
};

layout(std430, set = 0, binding = 113) readonly buffer FarRegionTableRt
{
    FarLodRegionMetaRt g_farRegions[];
};

layout(std430, set = 0, binding = 114) readonly buffer FarBrickMetaPoolRt
{
    uvec4 g_farBricks[];
};

layout(std430, set = 0, binding = 115) readonly buffer FarBrickMaskPoolRt
{
    uvec2 g_farBrickMasks[];
};

layout(std430, set = 0, binding = 116) readonly buffer FarVoxelMatPoolRt
{
    uint g_farVoxelMats[];
};

layout(std140, set = 0, binding = 117) uniform FarLodParamsUBORt
{
    ivec3 tlasAnchorInt;
    uint activeFlag;
    float maxTraceDist;
    uint grassTilesPacked;
    uint flags; // bit0=hasAtlas
    uint pad0;
} farLodParams;

uint farRtFetchVoxelMat(uint brickId, uint voxelBaseOffset, uint subIdx, uint bitIdx)
{
    uint rank = 0u;
    for (uint s = 0u; s < subIdx; ++s)
    {
        uvec2 sm = g_farBrickMasks[brickId * 8u + s];
        rank += bitCount(sm.x) + bitCount(sm.y);
    }
    uvec2 cm = g_farBrickMasks[brickId * 8u + subIdx];
    if (bitIdx < 32u)
    {
        uint lowMask = (1u << bitIdx) - 1u;
        rank += bitCount(cm.x & lowMask);
    }
    else
    {
        uint highMask = (1u << (bitIdx - 32u)) - 1u;
        rank += bitCount(cm.x) + bitCount(cm.y & highMask);
    }
    return g_farVoxelMats[voxelBaseOffset + rank];
}

bool farRtIntersectBrickDDA(
    uint regIdx,
    uint primIdx,
    ivec3 rayOriginInt,
    vec3 rayOriginFrac,
    vec3 rayDir,
    float tMinCurrent,
    float tMaxCurrent,
    bool skipWater,
    out float outTHit,
    out vec3 outNormal,
    out uint outBrickId,
    out uint outVoxelBase,
    out uint outSubIdx,
    out uint outBitIdx,
    out uint outLod)
{
    FarLodRegionMetaRt reg = g_farRegions[regIdx];
    uint brickId = reg.brickBaseIndex + primIdx;
    uvec4 rawMeta = g_farBricks[brickId];

    int localBrickX = bitfieldExtract(int(rawMeta.x), 0, 16);
    int localBrickY = bitfieldExtract(int(rawMeta.x), 16, 16);
    int localBrickZ = bitfieldExtract(int(rawMeta.y), 0, 16);
    uint subMask = (rawMeta.y >> 16u) & 0xFFu;
    uint bmFlags = (rawMeta.y >> 24u) & 0xFFu;
    uint voxelBase = rawMeta.z;
    uint pb = rawMeta.w;

    uint lod = reg.lodLevel;
    int xzStepInt = int(1u << lod);
    float invXzStep = 1.0 / float(xzStepInt);

    ivec3 brickWorldOrigin = ivec3(
        reg.originWorldX + localBrickX * (8 * xzStepInt),
        reg.originWorldY + localBrickY * 8,
        reg.originWorldZ + localBrickZ * (8 * xzStepInt)
    );
    vec3 origRelBrick = vec3(rayOriginInt - brickWorldOrigin) + rayOriginFrac;

    vec3 invScale = vec3(invXzStep, 1.0, invXzStep);
    vec3 localOrigin = origRelBrick * invScale;
    vec3 localDir = rayDir * invScale;

    vec3 safeDir = vec3(
        abs(localDir.x) < 1.0e-7 ? (localDir.x < 0.0 ? -1.0e-7 : 1.0e-7) : localDir.x,
        abs(localDir.y) < 1.0e-7 ? (localDir.y < 0.0 ? -1.0e-7 : 1.0e-7) : localDir.y,
        abs(localDir.z) < 1.0e-7 ? (localDir.z < 0.0 ? -1.0e-7 : 1.0e-7) : localDir.z
    );
    vec3 invDir = 1.0 / safeDir;

    ivec3 bMinI = ivec3(int(pb & 7u), int((pb >> 3u) & 7u), int((pb >> 6u) & 7u));
    ivec3 bMaxI = ivec3(int(((pb >> 9u) & 7u) + 1u), int(((pb >> 12u) & 7u) + 1u), int(((pb >> 15u) & 7u) + 1u));
    vec3 bMin = vec3(bMinI);
    vec3 bMax = vec3(bMaxI);

    vec3 t0 = (bMin - localOrigin) * invDir;
    vec3 t1 = (bMax - localOrigin) * invDir;
    vec3 tMinV = min(t0, t1);
    vec3 tMaxV = max(t0, t1);

    float tBoxEnter = max(max(tMinV.x, tMinV.y), tMinV.z);
    float tEnter = max(tMinCurrent, tBoxEnter);
    float tExit = min(tMaxCurrent, min(min(tMaxV.x, tMaxV.y), tMaxV.z));
    if (tEnter >= tExit)
    {
        return false;
    }

    int lastAxis = 0;
    if (tMinV.x >= tMinV.y && tMinV.x >= tMinV.z) lastAxis = 0;
    else if (tMinV.y >= tMinV.z) lastAxis = 1;
    else lastAxis = 2;

    float tSample = min(tEnter + 1.0e-4, 0.5 * (tEnter + tExit));
    ivec3 vPos = clamp(ivec3(floor(localOrigin + localDir * tSample)), bMinI, bMaxI - ivec3(1));

    ivec3 stepSign = ivec3(
        localDir.x >= 0.0 ? 1 : -1,
        localDir.y >= 0.0 ? 1 : -1,
        localDir.z >= 0.0 ? 1 : -1
    );
    vec3 nextBound = vec3(vPos) + vec3(greaterThanEqual(localDir, vec3(0.0)));
    vec3 tNext = (nextBound - localOrigin) * invDir;
    vec3 tDelta = abs(invDir);
    float tCur = tEnter;

    const bool brickHasWater = (bmFlags & 1u) != 0u;

    for (int iter = 0; iter < 24; ++iter)
    {
        if (tCur >= tExit) break;
        uint subIdx = ((uint(vPos.z) >> 2u) << 2u) | ((uint(vPos.y) >> 2u) << 1u) | (uint(vPos.x) >> 2u);
        if ((subMask & (1u << subIdx)) != 0u)
        {
            uvec2 mask64 = g_farBrickMasks[brickId * 8u + subIdx];
            uint bitIdx = ((uint(vPos.z) & 3u) << 4u) | ((uint(vPos.y) & 3u) << 2u) | (uint(vPos.x) & 3u);
            bool occ = (bitIdx < 32u)
                ? ((mask64.x & (1u << bitIdx)) != 0u)
                : ((mask64.y & (1u << (bitIdx - 32u))) != 0u);

            if (occ && skipWater && brickHasWater)
            {
                uint mw = farRtFetchVoxelMat(brickId, voxelBase, subIdx, bitIdx);
                if (((mw >> 23u) & 7u) == 1u)
                {
                    occ = false;
                }
            }

            if (occ)
            {
                outTHit = max(tCur, tMinCurrent);
                if (lastAxis == 0) outNormal = vec3(float(-stepSign.x), 0.0, 0.0);
                else if (lastAxis == 1) outNormal = vec3(0.0, float(-stepSign.y), 0.0);
                else outNormal = vec3(0.0, 0.0, float(-stepSign.z));
                outBrickId = brickId;
                outVoxelBase = voxelBase;
                outSubIdx = subIdx;
                outBitIdx = bitIdx;
                outLod = lod;
                return true;
            }
        }

        if (tNext.x <= tNext.y && tNext.x <= tNext.z)
        {
            tCur = tNext.x;
            tNext.x += tDelta.x;
            vPos.x += stepSign.x;
            lastAxis = 0;
            if (vPos.x < bMinI.x || vPos.x >= bMaxI.x) break;
        }
        else if (tNext.y <= tNext.z)
        {
            tCur = tNext.y;
            tNext.y += tDelta.y;
            vPos.y += stepSign.y;
            lastAxis = 1;
            if (vPos.y < bMinI.y || vPos.y >= bMaxI.y) break;
        }
        else
        {
            tCur = tNext.z;
            tNext.z += tDelta.z;
            vPos.z += stepSign.z;
            lastAxis = 2;
            if (vPos.z < bMinI.z || vPos.z >= bMaxI.z) break;
        }
    }
    return false;
}

bool farLodTraceShadowOccluded(vec3 worldOrigin, vec3 sunDir, float maxDist)
{
    if (farLodParams.activeFlag == 0u || maxDist <= 1.0)
    {
        return false;
    }
    float effMax = min(maxDist, farLodParams.maxTraceDist);
    // World Y bounds from the current level (cloudDensityRandParams.zw).
    // 精确收紧 effMax（正午/下午 2048m -> 300-500m，减少 4x-6x farLodTlas AABB/DDA 候选，100% 无损）。
    if (abs(cam.weatherParams.z - 1.0) < 0.25 && sunDir.y > 0.001)
    {
        if (worldOrigin.y >= cam.cloudDensityRandParams.w)
        {
            return false;
        }
        effMax = min(effMax, (cam.cloudDensityRandParams.w - worldOrigin.y) / sunDir.y);
    }
    if (effMax <= 4.0)
    {
        return false;
    }
    ivec3 origInt = ivec3(floor(worldOrigin));
    vec3 origFrac = worldOrigin - vec3(origInt);
    vec3 origTlas = vec3(origInt - farLodParams.tlasAnchorInt) + origFrac;

    rayQueryEXT sq;
    rayQueryInitializeEXT(
        sq,
        farLodTlas,
        gl_RayFlagsTerminateOnFirstHitEXT,
        0xFFu,
        origTlas,
        4.0,
        sunDir,
        effMax
    );

    int guard = 0;
    while (rayQueryProceedEXT(sq) && ++guard < 64)
    {
        if (rayQueryGetIntersectionTypeEXT(sq, false) == gl_RayQueryCandidateIntersectionAABBEXT)
        {
            uint regIdx = rayQueryGetIntersectionInstanceCustomIndexEXT(sq, false);
            uint primIdx = uint(rayQueryGetIntersectionPrimitiveIndexEXT(sq, false));
            float st;
            vec3 sn;
            uint sb, sv, ss, sbi, sl;
            if (farRtIntersectBrickDDA(
                    regIdx, primIdx,
                    origInt, origFrac,
                    sunDir, 4.0, effMax,
                    true,
                    st, sn, sb, sv, ss, sbi, sl))
            {
                rayQueryTerminateEXT(sq);
                return true;
            }
        }
    }
    return false;
}

bool farLodTraceRadiance(
    vec3 worldOrigin,
    vec3 rayDir,
    vec3 sunDir,
    float tMin,
    float maxDist,
    bool traceShadow,
    bool skipWater,
    out float outHitT,
    out vec3 outRadiance)
{
    outHitT = -1.0;
    outRadiance = vec3(0.0);
    if (farLodParams.activeFlag == 0u || maxDist <= tMin)
    {
        return false;
    }

    float bestT = min(maxDist, farLodParams.maxTraceDist);
    // World Y bounds from the current level (cloudDensityRandParams.zw).
    if (abs(cam.weatherParams.z - 1.0) < 0.25 && rayDir.y > 0.001)
    {
        if (worldOrigin.y >= cam.cloudDensityRandParams.w)
        {
            return false;
        }
        bestT = min(bestT, (cam.cloudDensityRandParams.w - worldOrigin.y) / rayDir.y);
        if (bestT <= tMin)
        {
            return false;
        }
    }
    ivec3 origInt = ivec3(floor(worldOrigin));
    vec3 origFrac = worldOrigin - vec3(origInt);
    vec3 origTlas = vec3(origInt - farLodParams.tlasAnchorInt) + origFrac;

    rayQueryEXT rq;
    rayQueryInitializeEXT(
        rq,
        farLodTlas,
        gl_RayFlagsNoneEXT,
        0xFFu,
        origTlas,
        tMin,
        rayDir,
        bestT
    );

    vec3 bestNormal = vec3(0.0, 1.0, 0.0);
    uint bestBrickId = 0u;
    uint bestVoxelBase = 0u;
    uint bestSubIdx = 0u;
    uint bestBitIdx = 0u;
    uint bestLod = 0u;
    bool hasHit = false;
    int guard = 0;

    while (rayQueryProceedEXT(rq) && ++guard < 96)
    {
        if (rayQueryGetIntersectionTypeEXT(rq, false) == gl_RayQueryCandidateIntersectionAABBEXT)
        {
            uint regIdx = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, false);
            uint primIdx = uint(rayQueryGetIntersectionPrimitiveIndexEXT(rq, false));
            float tHit;
            vec3 nHit;
            uint bId, vBase, sIdx, bIdx, hitLod;
            if (farRtIntersectBrickDDA(
                    regIdx, primIdx,
                    origInt, origFrac,
                    rayDir, tMin, bestT,
                    skipWater,
                    tHit, nHit, bId, vBase, sIdx, bIdx, hitLod))
            {
                if (tHit < bestT)
                {
                    bestT = tHit;
                    bestNormal = nHit;
                    bestBrickId = bId;
                    bestVoxelBase = vBase;
                    bestSubIdx = sIdx;
                    bestBitIdx = bIdx;
                    bestLod = hitLod;
                    hasHit = true;
                    rayQueryGenerateIntersectionEXT(rq, tHit);
                }
            }
        }
    }

    if (!hasHit)
    {
        return false;
    }

    uint matWord = farRtFetchVoxelMat(bestBrickId, bestVoxelBase, bestSubIdx, bestBitIdx);
    uint tileId = matWord & 0x7FFu;
    vec3 tint = vec3(
        float((matWord >> 19u) & 15u),
        float((matWord >> 15u) & 15u),
        float((matWord >> 11u) & 15u)
    ) * (1.0 / 15.0);
    uint matClass = (matWord >> 23u) & 7u;
    uint aux4 = (matWord >> 26u) & 15u;
    uint skyAo2 = (matWord >> 30u) & 3u;
    float skyAo = clamp((6.0 + 3.0 * float(skyAo2)) * (1.0 / 15.0), 0.12, 1.0);

    vec3 albedo = tint;
    if (tileId < 2047u && (farLodParams.flags & 1u) != 0u)
    {
        uint grassTopTile = farLodParams.grassTilesPacked & 0xFFFFu;
        uint grassSideTile = farLodParams.grassTilesPacked >> 16u;
        uint effTileId = tileId;
        if (matClass == 0u && abs(bestNormal.y) < 0.5 && tileId == grassTopTile && grassSideTile < 2047u)
        {
            effTileId = grassSideTile;
        }
        const float TILE_UV_SIZE = 1.0 / 64.0;
        vec2 tileOrigin = vec2(float(effTileId & 63u), float(effTileId >> 6u)) * TILE_UV_SIZE;
        vec4 texMacro = textureLod(voxyLodAtlas, tileOrigin + vec2(0.5 * TILE_UV_SIZE), 4.0);
        if (matClass == 0u && abs(bestNormal.y) < 0.5)
        {
            albedo = texMacro.rgb * mix(vec3(1.0), tint, clamp(1.0 - texMacro.a, 0.0, 1.0));
        }
        else
        {
            albedo = texMacro.rgb * tint;
        }
    }

    // 轻量化物理着色（与主 RT rgen_main_body mode=16 同源太阳/天空/环境/夜景灯火）
    const bool isOverworld = abs(cam.weatherParams.z - 1.0) < 0.25;
    const bool isNether = abs(cam.weatherParams.z - 2.0) < 0.25;
    vec3 effSunDir = normalize(sunDir);
    float dayFactor = smoothstep(0.02, 0.25, effSunDir.y);

    vec3 lit = vec3(0.0);
    if (matClass == 4u)
    {
        vec3 linEm = albedo * albedo;
        lit = linEm * mix(vec3(1.0, 0.48, 0.14), vec3(1.0), 0.30) * mix(5.5, 4.0, dayFactor)
            + albedo * getSurfaceAmbientRadiance(bestNormal);
    }
    else if (matClass == 1u)
    {
        // 反射/GI 击中远景水面：给出自然深水+天空菲涅尔近似
        vec3 skyRefl = isOverworld
            ? samplePhysicalClearSkyForAerialPerspective(normalize(vec3(rayDir.x, max(abs(rayDir.y), 0.08), rayDir.z)))
            : getSurfaceAmbientRadiance(bestNormal);
        lit = mix(albedo * 0.22, skyRefl, 0.55);
    }
    else
    {
        float ndotl = max(dot(bestNormal, effSunDir), 0.0);
        float sunVis = 1.0;
        if (traceShadow && !isNether && effSunDir.y > 0.02 && ndotl > 0.02)
        {
            vec3 hitWorld = worldOrigin + rayDir * bestT + bestNormal * max(0.15, float(1u << bestLod) * 0.12);
            if (farLodTraceShadowOccluded(hitWorld, effSunDir, 1024.0))
            {
                sunVis = 0.0;
            }
        }
        vec3 sunRad = isNether
            ? vec3(0.0)
            : (getTimeDrivenSkyLightColor() * 3.2 * getTimeDrivenSkyLightRadianceScale());
        vec3 skyGi = isNether
            ? vec3(0.24, 0.095, 0.06)
            : samplePhysicalClearSkyForAerialPerspective(normalize(mix(bestNormal, vec3(0.0, 1.0, 0.0), 0.65)));
        float hemiLift = mix(0.50, 1.0, clamp(bestNormal.y, 0.0, 1.0));
        lit = albedo * (
            sunRad * sunDiffuseStrength() * ndotl * sunVis * 0.318309886 +
            skyGi * mix(0.65, 1.0, skyAo) * hemiLift * (isOverworld ? 1.55 : 0.9) +
            getSurfaceAmbientRadiance(bestNormal) * mix(0.85, 1.0, skyAo)
        );
        if (aux4 > 0u)
        {
            float auxF = float(aux4) * (1.0 / 15.0);
            float nightBoost = 1.0 - smoothstep(0.0, 0.18, effSunDir.y);
            lit += vec3(1.0, 0.42, 0.10) * (pow(auxF, 2.4) * 1.45 * nightBoost);
        }
    }

    if (isOverworld && cam.waterSimState.w == 0u)
    {
        lit = applyClearSkyAerialPerspective(lit, worldOrigin, rayDir, bestT);
    }

    outHitT = bestT;
    outRadiance = max(lit, vec3(0.0));
    return true;
}

#endif // ORION_FAR_VOXEL_RT_PHASE2
#endif // RGEN_FAR_VOXEL_RT_GLSL
