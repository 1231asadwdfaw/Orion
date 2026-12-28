// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef RGEN_LOCAL_LIGHTS_GLSL
#define RGEN_LOCAL_LIGHTS_GLSL

// =====================================================
// 2026-11-23 M1: Pruned legacy local-light helpers.
//
// Retained strictly for the two active callers:
//   - dynamicLightBRDF: shared Cook-Torrance GGX + Lambert BRDF used by
//     block lights (evaluateVPTRISDirectLightingSingle / Pairwise MIS tail)
//     and dynamic moving lights (evaluateDynamicLightRISDirect).
//   - g2bSampleDiffuseDirectionMIS: called at primary/secondary GI bounce
//     points in rgen_main_body.glsl (LL_P3_ENABLE_G2B_LOCAL_GUIDE == false).
// =====================================================

vec3 dynamicLightBRDF(
    vec3 N,
    vec3 V,
    vec3 L,
    vec3 albedo,
    vec3 f0,
    float metallic,
    float roughness
)
{
    float NdotL = max(dot(N, L), 0.0);
    if(NdotL <= 0.0)
    {
        return vec3(0.0);
    }
    if(f0.x < 0.0)
    {
        return albedo * (BSDF_LOCAL_DIFFUSE_SCALE * NdotL);
    }

    float specularRoughness =
        max(roughness, BSDF_LOCAL_MIN_SPEC_ROUGHNESS);

    float NdotV = max(dot(N, V), 1.0e-4);

    BsdfTerms bsdf =
        evalBSDFTerms(
            N,
            V,
            L,
            f0,
            metallic,
            specularRoughness,
            NdotV,
            true,
            // 2026-12-05：本地光暂不传金属码（调用链跨 rt_test.rgen，签名改动
            // 留待顾问确认）；-1 ⇒ 保持 Schlick，逐位回退。
            -1
        );

    vec3 diffuseTerm =
        bsdf.kD * albedo * (NdotL * BSDF_LOCAL_DIFFUSE_SCALE);
    vec3 specularTerm =
        bsdf.specular * (NdotL * BSDF_LOCAL_SPECULAR_SCALE);

#if ORION_ANISOTROPIC_GGX
    // 2026-12-06 Item 9: Brushed metal / directional grain anisotropy under local lights.
    {
        const float localAniso = computeSurfaceAnisotropy(
            metallic,
            specularRoughness,
            max(f0.r, max(f0.g, f0.b)),
            0.35);
        if(localAniso > 0.05)
        {
            vec3 anisoT, anisoB;
            buildAxisAlignedTangentFrame(N, anisoT, anisoB);
            float ax, ay;
            computeAnisoRoughnessAlphas(specularRoughness, localAniso, ax, ay);
            const vec3 anisoH = normalize(V + L);
            const float anisoD = distributionGGXAniso(N, anisoT, anisoB, anisoH, ax, ay);
            const float anisoV = visibilitySmithGGXCorrelatedAniso(
                NdotV, NdotL,
                dot(anisoT, V), dot(anisoB, V),
                dot(anisoT, L), dot(anisoB, L),
                ax, ay);
            specularTerm = anisoD * anisoV * bsdf.F *
                multiscatterEnergyCompensation(f0, specularRoughness) *
                (NdotL * BSDF_LOCAL_SPECULAR_SCALE);
        }
    }
#endif

#if ORION_MATERIAL_SHEEN
    // 2026-12-06 Item 5: Charlie sheen lobe under local lights (wool/moss/fabric).
    vec3 localSheenTerm = vec3(0.0);
    {
        const float localSheenWeight = computeSheenWeight(
            roughness,
            metallic,
            max(f0.r, max(f0.g, f0.b)),
            0.55,
            false,
            0.0);
        if(localSheenWeight > 0.01)
        {
            float sheenDiffScale = 1.0;
            localSheenTerm = evalCharlieSheen(
                N, V, L, albedo,
                localSheenWeight * 0.75,
                max(roughness, 0.55),
                sheenDiffScale) * BSDF_LOCAL_DIFFUSE_SCALE;
            diffuseTerm *= sheenDiffScale;
        }
    }
#else
    const vec3 localSheenTerm = vec3(0.0);
#endif

    // =====================================================
    // 2026-12-05 半成品补完：本地光静态清漆的双瓣叠加。
    //
    // 本地光没有 wetness 变量（调用链跨 rt_test.rgen），用 roughness
    // 启发式：光滑、低金属度的底材获得一层 IOR≈1.5 的清漆瓣。
    // 与主太阳路径的 wetCoatWeight 相互独立；雨湿清漆仍由后者负责。
    // A/B：-DORION_LOCAL_CLEARCOAT=0 逐位回到旧档。
    // =====================================================
#ifndef ORION_LOCAL_CLEARCOAT
#define ORION_LOCAL_CLEARCOAT 1
#endif
    vec3 coatTerm = vec3(0.0);
#if ORION_LOCAL_CLEARCOAT
    {
        // 2026-12-05 顾问裁决：与太阳路径共用 computeStaticCoatWeight。
        // 本地光链拿不到 LabPBR porosity，传 0.0（不排除多孔）；
        // 旧式 (roughness < 0.34) 阈值过松，会把普通石头/木板刷成油漆。
        const float staticCoat = computeStaticCoatWeight(
            roughness,
            max(f0.r, max(f0.g, f0.b)),
            metallic,
            0.0);
        if(staticCoat > 0.01)
        {
            const float coatRough = mix(0.10, 0.045, staticCoat);
            const vec3 coatH = normalize(V + L);
            const float coatVdotH = max(dot(V, coatH), 0.0);
            const vec3 coatF =
                fresnelSchlick(coatVdotH, vec3(0.04)) * staticCoat;
            const float coatD = distributionGGX(N, coatH, coatRough);
            const float coatV =
                visibilitySmithGGXCorrelated(NdotV, NdotL, coatRough);
            coatTerm = coatD * coatV * coatF *
                (NdotL * BSDF_LOCAL_SPECULAR_SCALE);
        }
    }
#endif
    return diffuseTerm + specularTerm + localSheenTerm + coatTerm;
}

void g2bSampleDiffuseDirectionMIS(
    vec3 surfacePos,
    vec3 surfaceNormal,
    inout uint rngState,
    out vec3 sampledDirection,
    out float bsdfToMixtureWeight,
    bool useLocalGuide
)
{
    vec3 N = normalize(surfaceNormal);
    sampledDirection = sampleHemisphereCosine(N, rngState);
    bsdfToMixtureWeight = 1.0;
}

#endif
