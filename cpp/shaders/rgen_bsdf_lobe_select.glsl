// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef RGEN_BSDF_LOBE_SELECT_GLSL
#define RGEN_BSDF_LOBE_SELECT_GLSL

#ifndef ORION_STOCHASTIC_BSDF_LOBE_SPLIT
#define ORION_STOCHASTIC_BSDF_LOBE_SPLIT 1
#endif
// 2026-12-13 R10-7: 干燥非金属粗糙墙面（石/砖/混凝土）光泽反射跳过门限收紧，
// 减少 k2loc_glossy 派发像素（金属、潮湿、光滑表面 <0.42 完全不受影响）。回退：置 0。
#ifndef ORION_GLOSSY_LOD_R10
#define ORION_GLOSSY_LOD_R10 1
#endif
// 2026-12-22 (§126): 干燥电介质半光滑面（0.14<=rough<0.30，F0≈0.04 宽 GGX 瓣）降为 Level 1
// (50% 棋盘 + 严格无偏 2x 权重)，0.48<=rough<0.65 降为 Level 2 (25% + 4x 权重)；
// 全部金属 (f0MetalCode>=230)、锐利镜面 (<0.14) 与雨天/湿面 100% 保持 Level 0 全分辨率。
// 解决现代 PBR 包室内/高楼 glLvl0 飙至 50.7 万 (80% 全屏) 拖爆 k2sunb 的失衡。回退：置 0。
#ifndef ORION_GLOSSY_LOD_V2
#define ORION_GLOSSY_LOD_V2 1
#endif

// Metals have almost no diffuse lobe. Keep the existing quarter-rate
// reflection for them beyond the ordinary ten-chunk glossy cutoff.
bool orionGlossyInRange(float distanceToHit, float tierScale, int metalCode)
{
    return distanceToHit < 160.0 * tierScale || metalCode >= 230;
}

// Test the dry material before the shading/AA roughness floor.
bool orionMirrorCandidate(int code, float dryRoughness)
{
    return code >= 230 && dryRoughness <= 0.003;
}

int orionComputeGlossySampleLevel(
    float primaryHitDistance,
    float tierScale,
    float glossyFullResDistance,
    bool glossyRoughLodEnabled,
    bool wetPossible,
    int f0MetalCode,
    float roughness,
    float pbr2ReflectionStrength
)
{
    if(orionMirrorCandidate(f0MetalCode, roughness)) return 0;
    int glossySampleLevel = 0;
    if(primaryHitDistance >= glossyFullResDistance &&
       primaryHitDistance < 128.0 * tierScale)
    {
        glossySampleLevel = 1;
    }
    else if(primaryHitDistance >= 128.0 * tierScale &&
            orionGlossyInRange(primaryHitDistance, tierScale, f0MetalCode))
    {
        glossySampleLevel = 2;
    }
    else if(primaryHitDistance >= 160.0 * tierScale)
    {
        glossySampleLevel = 3;
    }

    if(!wetPossible)
    {
        if(pbr2ReflectionStrength <= 0.0)
        {
            glossySampleLevel = 3;
        }
        else if(glossyRoughLodEnabled)
        {
#if ORION_GLOSSY_LOD_R10
            if(f0MetalCode <= 15 &&
               (roughness >= 0.72 ||
                (primaryHitDistance >= 32.0 * tierScale && roughness >= 0.55) ||
                (primaryHitDistance >= 56.0 * tierScale && roughness >= 0.42)))
#else
            if(f0MetalCode <= 15 &&
               (roughness >= 0.80 ||
                (primaryHitDistance >= 40.0 * tierScale && roughness >= 0.65) ||
                (primaryHitDistance >= 72.0 * tierScale && roughness >= 0.50)))
#endif
            {
                glossySampleLevel = 3;
            }
#if ORION_GLOSSY_LOD_V2
            else if(f0MetalCode < 230 && roughness >= 0.48)
            {
                glossySampleLevel = max(glossySampleLevel, 2);
            }
            else if(f0MetalCode < 230 && roughness >= 0.08)
            {
                glossySampleLevel = max(glossySampleLevel, 1);
            }
            else if(roughness >= 0.65)
            {
                glossySampleLevel = max(glossySampleLevel, 2);
            }
            else if(roughness >= 0.30)
            {
                glossySampleLevel = max(glossySampleLevel, 1);
            }
#else
            else if(roughness >= 0.65)
            {
                glossySampleLevel = max(glossySampleLevel, 2);
            }
            else if(roughness >= 0.30)
            {
                glossySampleLevel = max(glossySampleLevel, 1);
            }
#endif
        }
    }

    return glossySampleLevel;
}

void orionBsdfLobeSelect(
    ivec2 pixelCoord,
    uint frameCount,
    float dryRoughness,
    int dryF0MetalCode,
    int glossySampleLevel,
    bool glossyHalfSample,
    bool glossyQuarterSample,
    float diffuseGILodWeight,
    float sparseRadianceScale,
    bool rainActive,
    bool glossyCandidate,
    bool giCandidate,
    out bool keepGlossy,
    out float glossyWeightMul,
    out bool keepDiffuseGi,
    out float giWeightMul
)
{
    keepGlossy = glossyCandidate &&
        ((glossySampleLevel == 0) ||
         (glossySampleLevel == 1 && glossyHalfSample) ||
         (glossySampleLevel == 2 && glossyQuarterSample));
    glossyWeightMul = 1.0;
    keepDiffuseGi = giCandidate;
    giWeightMul = 1.0;

    // Pure metals (metallic == 1.0 => diffuse albedo factor (1 - metallic) == 0):
    // Diffuse GI contributes identically 0, so always skip Diffuse GI losslessly.
    if(dryF0MetalCode >= 230)
    {
        keepDiffuseGi = false;
        return;
    }

#if ORION_STOCHASTIC_BSDF_LOBE_SPLIT
    // Stochastic single-lobe BSDF split for semi-rough dielectrics when both
    // Glossy and Diffuse GI would otherwise trace on the same pixel.
    // Smooth mirrors (< 0.12), rain/shoreline-wet pixels, and far-field GI (> 2x LOD)
    // keep both lobes unchanged.
    if(glossyCandidate && giCandidate &&
       !rainActive &&
       dryRoughness >= 0.12 &&
       dryF0MetalCode < 230 &&
       diffuseGILodWeight <= 2.0)
    {
        if(glossySampleLevel == 0)
        {
            const float u = fract(
                0.5 +
                0.7548776662 * float(pixelCoord.x) +
                0.5698402910 * float(pixelCoord.y) +
                0.6180339887 * float(frameCount & 1023u));
            const float pSpec = (sparseRadianceScale > 1.05) ? 0.35 : 0.50;
            if(u < pSpec)
            {
                keepGlossy = true;
                glossyWeightMul = 1.0 / pSpec;
                keepDiffuseGi = false;
                giWeightMul = 1.0;
            }
            else
            {
                keepGlossy = false;
                glossyWeightMul = 1.0;
                keepDiffuseGi = true;
                giWeightMul = 1.0 / (1.0 - pSpec);
            }
        }
        else if(glossySampleLevel == 1)
        {
            if(sparseRadianceScale <= 2.1)
            {
                keepGlossy = glossyHalfSample;
                glossyWeightMul = 1.0;
                keepDiffuseGi = !glossyHalfSample;
                giWeightMul = 2.0;
            }
        }
        else if(glossySampleLevel == 2)
        {
            keepGlossy = glossyQuarterSample;
            glossyWeightMul = 1.0;
            keepDiffuseGi = !glossyQuarterSample;
            giWeightMul = 1.0 / 0.75;
        }
    }
#endif
}

#endif
