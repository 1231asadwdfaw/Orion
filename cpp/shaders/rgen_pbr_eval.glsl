// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0


int decodeF0MetalCode(
    float f0Metal
)
{
    return int(
        round(
            clamp(
                f0Metal,
                0.0,
                1.0
            ) *
            255.0
        )
    );
}


float decodeMetallicFromCode(
    int code
)
{
    return code >= 230
        ? 1.0
        : 0.0;
}


vec3 complexIorToF0(
    vec3 n,
    vec3 k
)
{
    vec3 nMinus1 =
        n - vec3(1.0);

    vec3 nPlus1 =
        n + vec3(1.0);

    return
        (
            nMinus1 * nMinus1 +
            k * k
        ) /
        (
            nPlus1 * nPlus1 +
            k * k
        );
}


vec3 decodeBaseF0(
    int code,
    vec3 albedo
)
{
    if(code <= 229)
    {
        return vec3(
            float(code) / 255.0
        );
    }

    if(code == 230)
    {
        // Iron
        return complexIorToF0(
            vec3(
                2.9114,
                2.9497,
                2.5845
            ),
            vec3(
                3.0893,
                2.9318,
                2.7670
            )
        );
    }

    if(code == 231)
    {
        // Gold
        return complexIorToF0(
            vec3(
                0.18299,
                0.42108,
                1.3734
            ),
            vec3(
                3.4242,
                2.3459,
                1.7704
            )
        );
    }

    if(code == 232)
    {
        // Aluminum
        return complexIorToF0(
            vec3(
                1.3456,
                0.96521,
                0.61722
            ),
            vec3(
                7.4746,
                6.3995,
                5.3031
            )
        );
    }

    if(code == 233)
    {
        // Chrome
        return complexIorToF0(
            vec3(
                3.1071,
                3.1812,
                2.3230
            ),
            vec3(
                3.3314,
                3.3291,
                3.1350
            )
        );
    }

    if(code == 234)
    {
        // Copper
        return complexIorToF0(
            vec3(
                0.27105,
                0.67693,
                1.3164
            ),
            vec3(
                3.6092,
                2.6248,
                2.2921
            )
        );
    }

    if(code == 235)
    {
        // Lead
        return complexIorToF0(
            vec3(
                1.9100,
                1.8300,
                1.4400
            ),
            vec3(
                3.5100,
                3.4000,
                3.1800
            )
        );
    }

    if(code == 236)
    {
        // Platinum
        return complexIorToF0(
            vec3(
                2.3757,
                2.0847,
                1.8453
            ),
            vec3(
                4.2655,
                3.7153,
                3.1365
            )
        );
    }

    if(code == 237)
    {
        // Silver
        return complexIorToF0(
            vec3(
                0.15943,
                0.14512,
                0.13547
            ),
            vec3(
                3.9291,
                3.1900,
                2.3808
            )
        );
    }

    // 255 = generic metal, use albedo as F0.
    // 238..254 先按 generic metal 处理。
    return albedo;
}


// =====================================================
// RR-6.2 - Specular Albedo approximation
// =====================================================

vec3 rrEnvBRDFApprox2(
    vec3 specularColor,
    float alpha,
    float NoV
)
{
    NoV = abs(NoV);

    float Xx = 1.0;
    float Xy = NoV;
    float Xz = NoV * NoV;
    float Xw = NoV * Xz;

    float Yx = 1.0;
    float Yy = alpha;
    float Yw = alpha * alpha * alpha;

    vec2 m1x =
        vec2(
            0.99044 * Xx - 1.28514 * Xy,
            1.29678 * Xx - 0.755907 * Xy
        );

    float biasDen =
        dot(
            vec3(
                1.0 * Xx + 2.92338 * Xy + 59.4188 * Xw,
                20.3225 * Xx - 27.0302 * Xy + 222.592 * Xw,
                121.563 * Xx + 626.13 * Xy + 316.627 * Xw
            ),
            vec3(
                Yx,
                Yy,
                Yw
            )
        );

    float bias =
        dot(
            m1x,
            vec2(
                Yx,
                Yy
            )
        ) /
        max(
            biasDen,
            1.0e-6
        );

    vec2 m3x =
        vec2(
            0.0365463 * Xx + 3.32707 * Xy,
            9.0632 * Xx - 9.04756 * Xy
        );

    float scaleDen =
        dot(
            vec3(
                1.0 * Xx + 3.59685 * Xz - 1.36772 * Xw,
                9.04401 * Xx - 16.3174 * Xz + 9.22949 * Xw,
                5.56589 * Xx + 19.7886 * Xz - 20.2123 * Xw
            ),
            vec3(
                Yx,
                Yy,
                Yw
            )
        );

    float scale =
        dot(
            m3x,
            vec2(
                Yx,
                Yy
            )
        ) /
        max(
            scaleDen,
            1.0e-6
        );

    bias *=
        clamp(
            specularColor.g * 50.0,
            0.0,
            1.0
        );

    return
        specularColor *
        max(
            scale,
            0.0
        ) +
        vec3(
            max(
                bias,
                0.0
            )
        );
}


vec3 fresnelSchlick(
    float cosTheta,
    vec3 F0
)
{
    // Exact x^5 expansion: same series as pow(x,5), off the SFU pipe and
    // slightly more accurate than the GPU pow approximation.
    vec3 x = vec3(1.0) - vec3(cosTheta);
    vec3 x2 = x * x;
    return
        F0 +
        (
            vec3(1.0) - F0
        ) *
        ((x2 * x2) * x);
}


// =====================================================
// 2026-12-05 半成品补完：精确导体 Fresnel（Filament / PBRT 公式）。
//
// 只对 230..237 的硬编码 LabPBR (n,k) 生效；238..255 generic metal 与
// <=229 电介质没有 (n,k)，返回 vec3(-1.0) 哨兵，由调用点退回 Schlick。
// 零数组、零运行期动态下标：if-else 由编译器展平为常量选择。
// A/B：-DORION_FRESNEL_CONDUCTOR_EXACT=0 全局退回 Schlick。
// =====================================================
#ifndef ORION_FRESNEL_CONDUCTOR_EXACT
#define ORION_FRESNEL_CONDUCTOR_EXACT 1
#endif

vec3 fresnelConductorExact(
    float cosTheta,
    int code
)
{
    vec3 n = vec3(0.0);
    vec3 k = vec3(0.0);
    if(code == 230)
    {
        // Iron
        n = vec3(2.9114, 2.9497, 2.5845);
        k = vec3(3.0893, 2.9318, 2.7670);
    }
    else if(code == 231)
    {
        // Gold
        n = vec3(0.18299, 0.42108, 1.3734);
        k = vec3(3.4242, 2.3459, 1.7704);
    }
    else if(code == 232)
    {
        // Aluminum
        n = vec3(1.3456, 0.96521, 0.61722);
        k = vec3(7.4746, 6.3995, 5.3031);
    }
    else if(code == 233)
    {
        // Chrome
        n = vec3(3.1071, 3.1812, 2.3230);
        k = vec3(3.3314, 3.3291, 3.1350);
    }
    else if(code == 234)
    {
        // Copper
        n = vec3(0.27105, 0.67693, 1.3164);
        k = vec3(3.6092, 2.6248, 2.2921);
    }
    else if(code == 235)
    {
        // Lead
        n = vec3(1.9100, 1.8300, 1.4400);
        k = vec3(3.5100, 3.4000, 3.1800);
    }
    else if(code == 236)
    {
        // Platinum
        n = vec3(2.3757, 2.0847, 1.8453);
        k = vec3(4.2655, 3.7153, 3.1365);
    }
    else if(code == 237)
    {
        // Silver
        n = vec3(0.15943, 0.14512, 0.13547);
        k = vec3(3.9291, 3.1900, 2.3808);
    }
    else
    {
        return vec3(-1.0);
    }

    // 2026-12-05 顾问修正：PBRT / Filament 复折射率导体 Fresnel。
    // 原实现漏用消光系数 k（写成了纯电介质公式），金/铜正面会算崩。
    // 本式无 sqrt，k1_glass 与主太阳腿的指令数/寄存器压力同步下降。
    const float c = clamp(cosTheta, 0.0, 1.0);
    const float c2 = c * c;
    const vec3 n2_k2 = n * n + k * k;
    const vec3 t0 = n2_k2 * c2;
    const vec3 t1 = 2.0 * n * c;
    const vec3 rs = (n2_k2 - t1 + vec3(c2)) /
        max(n2_k2 + t1 + vec3(c2), vec3(1.0e-6));
    const vec3 rp = (t0 - t1 + vec3(1.0)) /
        max(t0 + t1 + vec3(1.0), vec3(1.0e-6));
    return clamp(0.5 * (rs + rp), vec3(0.0), vec3(1.0));
}

#ifndef ORION_GENERIC_METAL_GRAZING_TINT
// 2026-12-25: Hue-preserving grazing Fresnel for LabPBR generic/custom metals
// (f0MetalCode >= 238, where F0 = albedo). Prevents dark saturated blocks encoded
// as generic metal (e.g. SPBR-21 lapis_block G=238, linear F0=(0.009,0.053,0.267))
// from exploding 10x into colorless silver-white at 10-20 deg grazing angles and
// drowning out their 16x16 albedo texture. True hardcoded conductors (230..237)
// keep exact complex (n,k) Fresnel; dielectrics (<=229) keep standard Schlick.
#define ORION_GENERIC_METAL_GRAZING_TINT 1
#endif

vec3 fresnelConductorOrSchlick(
    float cosTheta,
    vec3 f0,
    int f0MetalCode
)
{
#if ORION_FRESNEL_CONDUCTOR_EXACT
    vec3 F = fresnelConductorExact(cosTheta, f0MetalCode);
    if(F.x >= 0.0)
    {
        return F;
    }
#endif
#if ORION_GENERIC_METAL_GRAZING_TINT
    if(f0MetalCode >= 238)
    {
        const float c = clamp(cosTheta, 0.0, 1.0);
        const float f0Luma = dot(f0, vec3(0.2126, 0.7152, 0.0722));
        const float darkMetal = 1.0 - smoothstep(0.18, 0.65, f0Luma);
        const float x = 1.0 - c;
        const float x2 = x * x;
        const float x4 = x2 * x2;
        const float x5 = x4 * x;
        const vec3 fStd = f0 + (vec3(1.0) - f0) * x5;
        if(darkMetal <= 0.001)
        {
            return fStd;
        }
        const float x8 = x4 * x4;
        const float x16 = x8 * x8;
        const vec3 fTint = clamp(f0 * 1.85 + vec3(0.025), f0, vec3(1.0));
        const vec3 fPres = f0 + (fTint - f0) * x5 + (vec3(1.0) - fTint) * x16;
        return mix(fStd, fPres, darkMetal);
    }
#endif
    return fresnelSchlick(cosTheta, f0);
}

// Keep DLSS-RR specular albedo guide aligned with ORION_GENERIC_METAL_GRAZING_TINT
// so dark colored generic metals are not demodulated against a bright white grazing guide.
vec3 rrSpecularAlbedoForCode(
    vec3 specularColor,
    float alpha,
    float NoV,
    int f0MetalCode
)
{
    const vec3 envSpec = rrEnvBRDFApprox2(specularColor, alpha, NoV);
#if ORION_GENERIC_METAL_GRAZING_TINT
    if(f0MetalCode >= 238)
    {
        const float f0Luma = dot(specularColor, vec3(0.2126, 0.7152, 0.0722));
        const float darkMetal = 1.0 - smoothstep(0.18, 0.65, f0Luma);
        if(darkMetal > 0.001)
        {
            const vec3 tintedF = fresnelConductorOrSchlick(abs(NoV), specularColor, f0MetalCode);
            return mix(envSpec, tintedF * (1.0 - 0.15 * clamp(alpha, 0.0, 1.0)), darkMetal);
        }
    }
#endif
    return envSpec;
}


// =====================================================
// 2026-12-05 顾问裁决：静态清漆的统一二维判据。
//
// 太阳路径与本地光路径共用，避免本地光旧阈值（roughness < 0.34）把
// 普通石头/木板刷成油漆。
//   1. 仅极光滑表面：smoothness > 0.78（roughness < 0.0484）
//   2. 仅普通电介质：F0 < 0.08（排除金属 / 钻石 / 高折射率宝石）
//   3. 排除多孔材质：porosity 越高越不吃清漆
// =====================================================
float computeStaticCoatWeight(
    float roughness,
    float f0Max,
    float metallic,
    float porosity
)
{
    const float smoothness = 1.0 - sqrt(clamp(roughness, 0.0, 1.0));
    const float smoothMask = clamp((smoothness - 0.78) * 5.0, 0.0, 1.0);
    const float dielectricMask = (1.0 - clamp(metallic, 0.0, 1.0)) *
        clamp((0.08 - f0Max) * 25.0, 0.0, 1.0);
    const float nonPorousMask = 1.0 - clamp(porosity * 2.0, 0.0, 1.0);
    return smoothMask * dielectricMask * nonPorousMask;
}


// =====================================================
// PBR-1B - Burley diffuse angular / roughness response
//
// Reimplemented for this Vulkan RT path from the same
// Disney Burley model used by the reference shader.
//
// IMPORTANT:
// - f90 base = 0.5
// - roughness factor = 2.0
// - Schlick exponent = 5
// - 1/PI is intentionally NOT applied here.
//
// This keeps the project's existing diffuse energy scale
// and only imports the Burley angular/roughness response.
// =====================================================
float evaluateBurleyDiffuseAngular(
    vec3 N,
    vec3 V,
    vec3 L,
    float roughness
)
{
    vec3 H =
        normalize(
            V + L
        );


    float LdotH =
        clamp(
            dot(L, H),
            0.0,
            1.0
        );


    float NdotL =
        clamp(
            dot(N, L),
            0.0,
            1.0
        );


    float NdotV =
        clamp(
            dot(N, V),
            0.0,
            1.0
        );


    float f90 =
        0.5 +
        2.0 *
        roughness *
        LdotH *
        LdotH;


    float nl = 1.0 - NdotL;
    float nl2 = nl * nl;
    float lightScatter =
        1.0 +
        (f90 - 1.0) *
        ((nl2 * nl2) * nl);

    float nv = 1.0 - NdotV;
    float nv2 = nv * nv;
    float viewScatter =
        1.0 +
        (f90 - 1.0) *
        ((nv2 * nv2) * nv);


    return
        NdotL *
        lightScatter *
        viewScatter;
}


// =====================================================
// PBR-2 - Reference-shader rough-specular reflection gate
//
// Active reference settings:
//   ENABLE_ROUGH_SPECULAR
//   TEXTURE_PBR_FORMAT = 1
//   ROUGHNESS_CLAMP = 2
//
// Original material logic, reimplemented for this RT path:
//   x = saturate(perceptualSmoothness * 2.5 - 0.85)
//   reflectionStrength = curveTop(x)
//   curveTop(x) = 1 - (x - 1)^2
//   LabPBR metal code >= 230 forces reflectionStrength to 1.
//
// For opaque specular tracing the reference shader uses this as
// a tracing gate (> 0), not as an extra multiplier on the final
// reflection radiance. We keep the same behavior here.
// =====================================================
float evaluatePBR2ReflectionStrength(
    float encodedRoughness,
    int f0MetalCode
)
{
    // Current payload stores:
    //   roughness = (1 - perceptualSmoothness)^2
    // Recover the original LabPBR smoothness before the later
    // shading roughness clamp is applied.
    float perceptualSmoothness =
        1.0 -
        sqrt(
            clamp(
                encodedRoughness,
                0.0,
                1.0
            )
        );


    float x =
        clamp(
            perceptualSmoothness * 2.5 - 0.85,
            0.0,
            1.0
        );


    float shifted =
        x - 1.0;


    float reflectionStrength =
        1.0 - shifted * shifted;


    if(f0MetalCode >= 230)
    {
        reflectionStrength =
            1.0;
    }


    return
        clamp(
            reflectionStrength,
            0.0,
            1.0
        );
}


float distributionGGX(
    vec3 N,
    vec3 H,
    float roughness
)
{
    float a =
        roughness * roughness;

    float a2 =
        a * a;

    float NdotH =
        max(
            dot(N, H),
            0.0
        );

    float NdotH2 =
        NdotH * NdotH;

    float denom =
        NdotH2 *
        (
            a2 - 1.0
        ) +
        1.0;

    return
        a2 /
        max(
            PI * denom * denom,
            1.0e-6
        );
}


float geometrySchlickGGX(
    float NdotX,
    float roughness
)
{
    float r =
        roughness + 1.0;

    float k =
        (r * r) / 8.0;

    return
        NdotX /
        (
            NdotX * (1.0 - k) + k
        );
}


float geometrySmith(
    vec3 N,
    vec3 V,
    vec3 L,
    float roughness
)
{
    float NdotV =
        max(
            dot(N, V),
            0.0
        );

    float NdotL =
        max(
            dot(N, L),
            0.0
        );

    float ggxV =
        geometrySchlickGGX(
            NdotV,
            roughness
        );

    float ggxL =
        geometrySchlickGGX(
            NdotL,
            roughness
        );

    return
        ggxV * ggxL;
}

float visibilitySmithGGXCorrelated(
    float NdotV,
    float NdotL,
    float roughness
)
{
    float a = roughness * roughness;
    float a2 = a * a;
    float ggxV = NdotL * sqrt(NdotV * NdotV * (1.0 - a2) + a2);
    float ggxL = NdotV * sqrt(NdotL * NdotL * (1.0 - a2) + a2);
    return 0.5 / max(ggxV + ggxL, 1.0e-5);
}

// 2026-11-25 Batch O: Lagarde/Frostbite analytical specular occlusion from RTAO.
float computeSpecularOcclusion(
    float NdotV,
    float ao,
    float roughness
)
{
    return clamp(
        pow(max(NdotV + ao, 1.0e-4), exp2(-16.0 * roughness - 1.0)) - 1.0 + ao,
        0.0,
        1.0
    );
}

// 2026-11-28 Batch AS: Jimenez et al. (SIGGRAPH 2016) Multi-Bounce Colored AO.
// Returns vec3(1.0) when ao >= 1.0; preserves saturated multi-bounce tint inside crevices.
vec3 computeMultiBounceAO(float ao, vec3 albedo)
{
    const float clampedAo = clamp(ao, 0.0, 1.0);
    const vec3 a = 2.0404 * albedo - vec3(0.3324);
    const vec3 b = -4.7951 * albedo + vec3(0.6417);
    const vec3 c = 2.7552 * albedo + vec3(0.6903);
    return max(vec3(clampedAo), ((clampedAo * a + b) * clampedAo + c) * clampedAo);
}

// =====================================================
// 2026-10-16 多散射能量补偿（Kulla-Conty 近似，免 LUT）
//
// 单散射 GGX 的遮蔽项把"被微表面挡回来的能量"直接丢掉，粗糙材质的镜面
// 因此偏暗（Furnace 测试不守恒）。补偿系数 = 1 + F0·(1/Eavg - 1)
// （Filament《Physically Based Rendering in Filament》多散射补偿的解析
// 形式，其 dfg.y 即 Eavg）。本仓无 DFG LUT，Eavg 由 MC 积分自拟口径：
// height-correlated exact Smith GGX（与 Filament DFG LUT 同口径）、
// α = 感知粗糙度²、11 个粗糙度点 × (1200 外 × 2000 内) 样本，四次多项式
// 最小二乘拟合，最大残差 0.0017（数据与拟合脚本在会话记录里）。
// 零粗糙度 Eavg=1 ⇒ 光滑材质逐位不受影响；介电质 F0≈0.04 ⇒ 粗糙端
// 最大抬升 ~2%（物理上正确——粗糙介电镜面同样丢能量）。
// 回退：-DGI_METAL_ENERGY_COMP=0 ⇒ Eavg 恒 1 ⇒ 逐位旧档。
// =====================================================
#ifndef GI_METAL_ENERGY_COMP
#define GI_METAL_ENERGY_COMP 1
#endif

#if GI_METAL_ENERGY_COMP
float ggxEavgApprox(
    float perceptualRoughness
)
{
    float r2 =
        perceptualRoughness * perceptualRoughness;

    return
        1.00068
        - 0.16407 * perceptualRoughness
        - 1.64700 * r2
        + 1.88283 * perceptualRoughness * r2
        - 0.66608 * r2 * r2;
}
#else
float ggxEavgApprox(
    float perceptualRoughness
)
{
    return 1.0;
}
#endif

vec3 multiscatterEnergyCompensation(
    vec3 f0,
    float perceptualRoughness
)
{
    return
        vec3(1.0) +
        f0 *
        (1.0 / ggxEavgApprox(perceptualRoughness) - 1.0);
}

// Point-sampled alpha: land maps to -1, still water to 0, compass flow to
// 1..8, impact/column to 9/10 and still banks to 10 + dry-neighbor bits.
int waterFlowAt(ivec2 cell)
{
    int a = int(texelFetch(waterBiomeMaskMap, cell, 0).a * 255.0 + 0.5);
    return a < 128 ? -1 : (255 - a) / 3;
}

#ifndef WATER_FALL_SIDE_STABLE_FIX
#define WATER_FALL_SIDE_STABLE_FIX 1
#endif

#include "water_events.glsl"
vec3 fallSheet(vec3 pos,vec3 n,float distanceToEye,float t){
    vec3 tangent=vec3(-n.z,0,n.x);
#if WATER_FALL_SIDE_STABLE_FIX
    // Anchor falling-sheet coordinates to world Y so player movement / waterSurfaceY
    // jumps never shift or drop vertical waterfall ripples.
    float x=pos.x+pos.z, y=pos.y;
    float impactBoost = (cam.glassCausticParams.w >= 0.5 && cam.waterSimSurfaceAndOrigin.x > -500.0)
        ? (1.-smoothstep(0.,.8,abs(pos.y-cam.waterSimSurfaceAndOrigin.x)))
        : 0.;
#else
    float x=pos.x+pos.z, y=pos.y-cam.waterSimSurfaceAndOrigin.x;
    float impactBoost = 1.-smoothstep(0.,.8,y);
#endif

    vec2 wide=fallBundle(x,y,t);
    vec2 cell=vec2(x*3.65,(y+t*2.94)*.84);
    vec2 q=fract(cell)-.5;
    float swirl=max(0.,1.-4.*dot(q,q));
    float turn=swirl*swirl*wide.y*(3.2+1.9*impactBoost);
    vec2 curl=turn*vec2(-q.y,q.x);
    float u=x+.027*wide.x+.19*curl.x;
    float v=y+.46*curl.y;
    vec2 folds=fallField(vec2(u*15.,(v+t*3.18)*1.39)+wide*.21);
#if WATER_FALL_SIDE_STABLE_FIX
    float lod=1.-smoothstep(6.,18.,distanceToEye);
#else
    float lod=1.-smoothstep(4.,10.,distanceToEye);
#endif
    vec2 thread=vec2(0);
    if(lod>0.)thread=fallField(vec2(u*43.,(v+t*3.41)*2.95)+folds*.48);
    vec2 slope=wide*vec2(.098,.039)+folds*vec2(.209,.076)
              +thread*vec2(.145,.062)*lod*(.86+.46*folds.y)+curl*.48;
    slope.x*=tangent.x+tangent.z;
    slope.y=clamp(slope.y,-.21,.21);
#if WATER_FALL_SIDE_STABLE_FIX
    return normalize(n+(tangent*slope.x+vec3(0,slope.y,0))*(1.-smoothstep(18.,36.,distanceToEye)));
#else
    return normalize(n+(tangent*slope.x+vec3(0,slope.y,0))*(1.-smoothstep(8.,16.,distanceToEye)));
#endif
}

vec2 waterRainRings(vec2 p,float rain,float strength,float radiusScale,float t,float pixel,vec2 projectDir,inout float crown){
 ivec2 base=ivec2(floor(p/rainCell-.5));
 vec2 sum=vec2(0);
 for(int j=0;j<4;++j){
  ivec2 id=base+ivec2(j&1,j>>1);
  float age;
  vec4 e=rainEvent(id,t,age);
  if(e.z>=rain)continue;
  float life=.36+.37*e.w;
  if(age>=life)continue;
  vec2 d=p-(vec2(id)+e.xy)*rainCell;
  float u=age/life;
  float size=min(.182,(.096+.086*e.w)*radiusScale);
  float front=size*(.08+u*(1.34-.42*u));
  // Broader ring profile keeps the crest resolved at oblique angles.
  float width=size*(.1284+.054*e.x+.036*u);
  float r=length(d);

// Project a short-lived raised rim back onto the water plane along view.
// The normal perturbation at its base is shared by reflection and refraction.
  if(age<.136 && pixel<.009 && dot(d,d)<.012){
    float b=age/.136;
    float arc=4.*b*(1.-b);
    float radius=size*(.086+.188*b);
    float height=size*.145*arc;
    vec2 lift=projectDir*height;
    vec2 uv=d-lift;
    float l=length(uv);
    vec2 v=uv/max(l,.0001);
    vec2 q=vec2(v.x*v.x-v.y*v.y,2.*v.x*v.y);
    vec2 q4=vec2(q.x*q.x-q.y*q.y,2.*q.x*q.y);
    float tip=dot(q4,vec2(q.x,-q.y))*.34+.5+.16*dot(q4,v);
    float shape=.32+.9*tip;
    // Intersect the view ray with a flared sheet. Project fractional
    // heights back to the base to estimate coverage and refracted facets.
    float film=0.;
    int count=pixel<.0016?20:6;
    for(int h=0;h<count;h++){
      float a=(float(h)+.5)/float(count);
      vec2 delta=d-lift*a;
      float len=length(delta);
      vec2 axis=delta/max(len,.0001);
      vec2 z2=vec2(axis.x*axis.x-axis.y*axis.y,2.*axis.x*axis.y);
      vec2 z4=vec2(z2.x*z2.x-z2.y*z2.y,2.*z2.x*z2.y);
      float spire=.43+.43*dot(z4,vec2(z2.x,-z2.y))+.14*dot(z4,axis);
      float path=len-radius*(.75+.25*a*a+.08*spire);
      float band=1.-smoothstep(.0005,max(pixel,.0038),abs(path));
      float cap=1.-smoothstep(.19+.81*spire,.3+.81*spire,a);
      film+=band*cap*(.3+.65*a);
    }
    film=1.-exp2(-film*(8./float(count)));
    float w=max(.0013,pixel*.78);
    float rim=l-radius*(1.+.24*(tip-.5))-dot(lift,v)*(shape-1.);
    float edge=(1.-smoothstep(.00035,w,abs(rim)))*smoothstep(.45,.98,tip);
    vec2 spray=d-1.52*lift;
    float drop=length(spray)-radius*1.24;
    vec2 beadDir=spray/max(length(spray),.0001);
    vec2 two=vec2(beadDir.x*beadDir.x-beadDir.y*beadDir.y,2.*beadDir.x*beadDir.y);
    float dots=two.x*(4.*two.x*two.x-3.);
    float bead=(1.-smoothstep(.00045,w,abs(drop)))*smoothstep(.948,.999,dots)*smoothstep(.14,.45,b);
    float cover=arc*(1.-smoothstep(.003,.009,pixel))*min(1.,.0032/w);
    crown=max(crown,cover*(film*.57+edge*.54+bead));
    float radial=(r-radius)/(.004+pixel);
    sum+=v*film*cover*.31+d/max(r,.001)*(.25*arc*radial*exp2(-radial*radial*1.3)*cover);
  }
  float x=(front-r)/width;
  if(x< -1.25 || x>3.7)continue;
  float first=x*exp2(-3.*x*x)*3.6;
  float tail=x-1.85;
  float wave=first+.99*tail*exp2(-2.25*tail*tail);
  float fade=smoothstep(0.,.07,u)*(1.-smoothstep(.23,1.,u));
  float aa=1.-smoothstep(.36,1.5,pixel/width);
  sum+=d/max(r,.006)*wave*fade*aa*(.105+.1175*e.w)*(e.w>.958?.56:1.);
 }
 return sum*strength;
}

vec3 rainReflectionNormal(vec3 n,vec2 p,float rain,float pixel){
    if(rain<=.48 || pixel>=.043)return n;
    float t=uintBitsToFloat(cam.padding);
    vec2 jitter=fallField(mat2(25.,-16.,16.,25.)*p+vec2(.69*sin(t*8.),.74*cos(t*9.7)));
    float c=cos(t*6.),s=sin(t*6.);
    jitter=mat2(c,s,-s,c)*jitter;
    jitter*=smoothstep(.48,.98,rain)*(1.-smoothstep(.011,.043,pixel))*.042;
    return normalize(n+vec3(jitter.x,0.,jitter.y));
}

vec3 waterFallNormal(vec3 pos, vec3 n, float distanceToEye)
{
#if WATER_FALL_SIDE_STABLE_FIX
    // Exposed vertical water side faces are inherently waterfall / column walls;
    // do not gate them on the single-Y-slice 2D waterBiomeMaskMap (which flickers
    // whenever waterSurfaceY jumps or the column lies outside the 12-block probe disk).
    if(distanceToEye >= 36.0) return n;
    return fallSheet(pos,n,distanceToEye,uintBitsToFloat(cam.padding));
#else
    if(distanceToEye >= 16.0 || cam.glassCausticParams.w < 0.5) return n;
    ivec2 cell = ivec2(floor(pos.xz - n.xz * 0.06 - cam.glassCausticParams.xy));
    if(any(lessThan(cell, ivec2(0))) || any(greaterThanEqual(cell, textureSize(waterBiomeMaskMap, 0)))) return n;
    int flow = waterFlowAt(cell);
    if(flow != 9 && flow != 10) return n;
    return fallSheet(pos,n,distanceToEye,uintBitsToFloat(cam.padding));
#endif
}

#include "surface_swell.glsl"

// Decode before interpolation. The grid is anchored to world multiples of
// eight, independent of the two-block movement threshold of the local mask.
float swellBiomeTap(ivec2 cell, float fallback)
{
    uvec2 rb = uvec2(texelFetch(waterBiomeMaskMap,cell,0).rb*255.0+0.5);
    uint kind = (rb.x & 2u) | ((rb.y >> 1u) & 1u);
    return kind==3u ? 1.0 : kind==2u ? 0.29 : kind==1u ? 0.095 : fallback;
}

float swellBiome(vec3 pos, float fallback)
{
    // 0.25 = regional samples only (high camera / no nearby surface).
    if(cam.glassCausticParams.w<=0.0) return fallback;
    vec2 delta=abs(pos.xz-cam.playerPositionAndWater.xz);
    float fade=smoothstep(148.0,172.0,max(delta.x,delta.y));
    if(fade>=1.0) return fallback;
    vec2 extent=vec2(textureSize(waterBiomeMaskMap,0));
    vec2 centre=extent*0.5;
    vec2 uv=pos.xz/8.0-floor((cam.glassCausticParams.xy+centre)/8.0)+centre;
    vec2 margin=min(uv,extent-1.0-uv);
    if(min(margin.x,margin.y)<=0.0) return fallback;
    ivec2 i=ivec2(floor(uv));
    vec2 f = smoothstep(vec2(0),vec2(1),fract(uv));
    float a = mix(swellBiomeTap(i,fallback),swellBiomeTap(i+ivec2(1,0),fallback),f.x);
    float b = mix(swellBiomeTap(i+ivec2(0,1),fallback),swellBiomeTap(i+ivec2(1,1),fallback),f.x);
    return mix(mix(a,b,f.y),fallback,fade);
}

float swellExposure(vec3 pos)
{
    float exposure = swellBiome(pos,0.29);
    vec2 grid = pos.xz-cam.glassCausticParams.xy;
    vec2 extent = vec2(textureSize(waterBiomeMaskMap,0));
    vec2 margin = min(grid,extent-grid);
    // Only use the eight-block neighbourhood while all taps are resident.
    vec2 fromEye = abs(pos.xz-cam.viewInverse[3].xz);
    float valid = (1.0-smoothstep(6.0,12.0,max(fromEye.x,fromEye.y))) *
        (1.0-smoothstep(22.0,30.0,abs(pos.y-cam.playerPositionAndWater.y))) *
        smoothstep(8.0,9.0,min(margin.x,margin.y)) *
        (1.0-smoothstep(0.35,0.95,abs(pos.y-cam.waterSimSurfaceAndOrigin.x)));
    if(cam.glassCausticParams.w<0.5 || valid<=0.0) return exposure;
    float open = 0.0;
    for(int i=0;i<4;++i)
    {
        vec2 dir = i==0 ? vec2(1,0) : i==1 ? vec2(-1,0) : i==2 ? vec2(0,1) : vec2(0,-1);
        open += smoothstep(0.10,0.68,textureLod(waterBiomeMaskMap,(grid+3.0*dir)/extent,0.0).a);
        open += smoothstep(0.10,0.68,textureLod(waterBiomeMaskMap,(grid+8.0*dir)/extent,0.0).a);
    }
    float local = mix(0.025,exposure,smoothstep(2.0,8.0,open));
    int flow = waterFlowAt(ivec2(grid));
    // Current direction is added by waterContactNormal. Rotating the world
    // coordinate basis per flow cell would create phase seams between blocks.
    if(flow>0 && flow<=10) local = min(local,0.05);
    return mix(exposure,local,valid);
}

// Preview strength 1.36 and time rate 1 at the stock 2 m/s, amplitude 0.5.
float swellTimeSeconds()
{
    return uintBitsToFloat(cam.padding)*clamp(cam.waterFftParams.w*3.5,0.0,1.6);
}

vec2 visibleBreaker(vec4 wave,vec2 pos,float lod,float dist)
{
    // Both components are exactly zero below the whitecap onset.
    float chop=clamp(cam.waterFftParams.z/3.0,0.0,1.0);
    if(cam.waterWaveShapeParams.y<=0.0 && (cam.waterWaveShapeParams.w<=1.0 || dist>=54.0)) return vec2(0);
    if(wave.x<=0.24 || dot(wave.yz,wave.yz)<=0.0144 || chop<=0.0)
        return vec2(0);
    float front=breakingFront(pos,wave,windDirXZ(),swellTimeSeconds());
    if(front<=0.0) return vec2(0);
    return swellBreak(wave,waterFoamField(pos,lod,dist),chop)*front;
}

float swellIntensity(float exposure)
{
    float wind = clamp(cam.waterFftParams.w*3.5,0.0,1.8);
    float gain = clamp(cam.waterFftParams.y*2.0,0.0,1.6)*
                 clamp(cam.waterFftParams2.z*0.5,0.0,1.5);
    return min(2.3,exposure*gain*(cam.waterStyleParams0.x/0.8)*(0.24+1.12*wind+0.52*clamp(cam.weatherParams.x,0.0,1.0)));
}

float swellSpacing() { return clamp(cam.waterWaveShapeParams.x/5.7,0.35,1.41); }
// Isolated, surface-bound caps on convex wave tops.
float crestTuft(vec2 p, vec4 w, float t, float fp, float spacing, vec2 wind, float waveScale) {
    if(w.x<=.25 || fp>=.8 || cam.waterWaveShapeParams.y<=0. || waveScale<=0.) return 0.;
    // Use the displaced crest in the same wind frame as swellHit.
    p=p*mat2(wind,vec2(-wind.y,wind.x));
    vec2 q=p/spacing;
    // The preview sampled 0.16 blocks at spacing 3/5.7. Hold the
    // radius fixed in wave coordinates as the world-space spacing changes.
    const vec2 stepX=vec2(.304,0.);
    const vec2 stepZ=stepX.yx;
#if DIRECTIONAL_SWELL_S171_OPT
    SwellProbeConst tc = swellMakeProbeConst(t, 0.);
    float center=swellProbeHeightConst(q,tc);
#else
    float center=swellProbeHeight(q,t,0.);
#endif
    float top=smoothstep(.31,.58,mix(w.x,center*(1.17*waveScale),.55));
    // Strength cannot exceed top. Below the final mask onset none of
    // the four neighbours or breakup textures can affect coverage.
    if(top<=.105) return 0.;
#if DIRECTIONAL_SWELL_S171_OPT
    float behind=swellProbeHeightConst(q-stepX,tc), ahead=swellProbeHeightConst(q+stepX,tc);
    float rim=.25*(behind+ahead+
                   swellProbeHeightConst(q-stepZ,tc)+swellProbeHeightConst(q+stepZ,tc));
#else
    float behind=swellProbeHeight(q-stepX,t,0.), ahead=swellProbeHeight(q+stepX,t,0.);
    float rim=.25*(behind+ahead+
                   swellProbeHeight(q-stepZ,t,0.)+swellProbeHeight(q+stepZ,t,0.));
#endif
    float convex=smoothstep(.002,.044,center-rim);
    float strength=top*(.13+.87*convex);
    if(strength<=.105) return 0.;
    // Wind-local slope is a continuous proxy for position across a passing crest.
    // It is estimated from the existing curvature probes, before micro-normal detail.
    float phase=smoothstep(-.135,.145,ahead-behind);
    float birth=smoothstep(.015,.39,phase);
    float tail=smoothstep(.49,.99,phase);
    float opening=.32+.68*birth;
    vec2 drift=p-vec2(.30,.043)*t;
    float group=foamNoise(drift*vec2(1.16,.94)+7.);
    vec2 uv=drift+.047*vec2(foamNoise(drift*5.1+t*.29),foamNoise(drift*4.7-t*.26));
    // Spread a passing tuft down the back face, with unequal shear across clusters.
    uv+=vec2(.105,.035*(group-.5))*tail;
    float patchy=foamNoise(uv*vec2(4.8,3.3)+group);
#if DIRECTIONAL_SWELL_S171_OPT
    float holes=fp<.075 ? mix(foamNoise(uv*vec2(16.2,13.8)+.83*patchy),.5,smoothstep(.015,.075,fp)) : .5;
    float fleck=fp<.035 ? mix(foamNoise(uv*52.+holes),.5,smoothstep(.005,.035,fp)) : .5;
    float lace=fp<.013 ? mix(foamNoise(uv*129.),.5,smoothstep(.002,.013,fp)) : .5;
#else
    float holes=mix(foamNoise(uv*vec2(16.2,13.8)+.83*patchy),.5,smoothstep(.015,.075,fp));
    float fleck=mix(foamNoise(uv*52.+holes),.5,smoothstep(.005,.035,fp));
    float lace=mix(foamNoise(uv*129.),.5,smoothstep(.002,.013,fp));
#endif
    // Late foam survives mainly in disconnected flecks.
    float cells=.38*group+.62*patchy;
    float aa=min(.125,fp*.76);
    float cluster=smoothstep(.405-aa,.695+aa,cells);
    float density=.36*strength+.048*birth-.115*tail+.20*group+.19*patchy+.16*holes+.09*fleck;
    float pores=.64*(holes-.5)+.43*(fleck-.5)+.29*(lace-.5);
    float fragments=smoothstep(.56-aa,.745+aa,density+pores*(.76+.78*tail));
    float core=smoothstep(.66-aa,.82+aa,density);
    float veil=mix(fragments,core,.14-.13*tail)*(.06+.94*cluster);
    veil*=opening*(1.-.68*tail);
    return .62*veil*smoothstep(.105,.44,strength)*smoothstep(.25,.42,w.x)*(1.-smoothstep(.14,.8,fp));
}

vec4 surfaceSwell(inout vec2 p, vec3 eye, vec2 wind, float t, float scale, float dist, float pixel, out vec2 shadingSlope)
{
    float spacing=swellSpacing();
    vec2 q=p/spacing;
    vec4 w=swellHit(q,eye,wind,t,scale/spacing,dist/spacing,pixel/spacing,shadingSlope);
    p=q*spacing;
    w.xw*=spacing;
    return w;
}

vec3 swellNormal(vec3 n,vec2 shadingSlope,float exposure,float lod)
{
    if(cam.waterFftParams.y<=0.0 || cam.waterFftParams2.z<=0.0) return n;
    float detail = mix(0.055,0.10,exposure)*(1.0-0.55*smoothstep(2.0,6.0,lod));
    vec2 slope = shadingSlope + clamp(-n.xz/max(n.y,0.35),vec2(-0.75),vec2(0.75))*detail;
    return normalize(vec3(-slope.x,1.0,-slope.y));
}

#ifndef WATER_CONTACT_S159_OPT
#define WATER_CONTACT_S159_OPT 1
#endif
vec3 waterContactNormal(vec3 pos, vec3 n, float distanceToEye, vec4 swell, float lod, out float wash)
{
    wash = 0.0;
    // Restore the wake attenuated by swellNormal's detail weight.
    if(cam.waterFftParams.y>0.0 && cam.waterFftParams2.z>0.0 &&
       cam.waterWaveParams.y>0.0 && cam.waterSimState.y!=0u)
    {
        float matchY=1.0-smoothstep(0.65,1.50,abs(pos.y-cam.waterSimSurfaceAndOrigin.x));
#if WATER_CONTACT_S159_OPT
        if(matchY > 0.0)
#endif
        {
            float border;
            vec2 wake=waterInteractionSlope(pos.xz,border);
            vec2 slope=waterBlendWaveSlopes(-n.xz/max(n.y,0.3),wake*(border*matchY*0.90),waterWaveBlendMode());
            n=normalize(vec3(-slope.x,1.0,-slope.y));
        }
    }
#if WATER_CONTACT_S159_OPT
    // 2026-12-27 (§159): Beyond 64m fade == 0 so ripple/bend == 0. When foam is disabled
    // (waterWaveShapeParams.y <= 0.0), wash is never read by waterWhitecaps either, so
    // returning early avoids waterBiomeMaskMap + 3-4 VLI hash lookups + swellWash (100% bit-exact).
    if(distanceToEye >= 64.0 && cam.waterWaveShapeParams.y <= 0.0) return n;
#endif
    ivec2 cell = ivec2(floor(pos.xz - cam.glassCausticParams.xy));
    ivec2 extent = textureSize(waterBiomeMaskMap,0);
    bool inMask = cam.glassCausticParams.w >= 0.5 &&
        all(greaterThanEqual(cell,ivec2(1))) && all(lessThan(cell,extent-1)) &&
        abs(pos.y-cam.waterSimSurfaceAndOrigin.x) <= 0.95;
    vec2 offset = fract(pos.xz)-0.5;
    int wet = inMask ? int(texelFetch(waterBiomeMaskMap,cell,0).a*255.0+0.5) : 0;
    int flow = wet >= 128 ? (255-wet)/3 : -1;
    // Impact foam follows the simulation, including the edges of wide falls.
    float fade = 1.0 - smoothstep(16.0,64.0,distanceToEye);
    float t = uintBitsToFloat(cam.padding);
    if(flow > 0 && flow <= 8)
    {
        float angle = float(flow - 1) * 0.785398163;
        vec2 dir = vec2(cos(angle), sin(angle));
        float phase = dot(dir, pos.xz) * 10.0 - t * 8.0;
        float ripple = sin(phase + 0.7 * sin(dot(vec2(-dir.y,dir.x), pos.xz) * 6.0));
        return normalize(n + vec3(dir.x, 0.0, dir.y) * (0.075 * fade * ripple));
    }
    if(flow == 9 || flow == 10 || distanceToEye>=120.0 || cam.waterFftParams.y<=0.0) return n;

    // Distance to the nearest solid face or exposed corner, in block units.
    // Air and unloaded voxels must not produce a shoreline.
    ivec3 wc = ivec3(floor(pos-vec3(0,0.06,0)));
    ivec2 side = ivec2(mix(vec2(-1),vec2(1),greaterThanEqual(offset,vec2(0))));
    vec2 edge = 0.5-abs(offset);
    int dry = max(flow-10,0);
    bool bx = (dry & (side.x < 0 ? 1 : 2)) != 0;
    bool bz = (dry & (side.y < 0 ? 4 : 8)) != 0;
    if(flow < 0) bx = (vliReadSourceVoxel(wc+ivec3(side.x,0,0)) & 3u) == 1u;
    if(flow < 0) bz = (vliReadSourceVoxel(wc+ivec3(0,0,side.y)) & 3u) == 1u;
    vec2 delta;
    if(bx || bz)
        delta = bx && (!bz || edge.x < edge.y) ? vec2(edge.x,0) : vec2(0,edge.y);
    else
    {
        if(inMask && wet>=128 && texelFetch(waterBiomeMaskMap,cell+side,0).a>0.49) return n;
        if(dot(edge,edge) > 0.25 ||
           (vliReadSourceVoxel(wc+ivec3(side.x,0,side.y)) & 3u) != 1u) return n;
        delta = edge;
    }
    float d = length(delta);
    vec2 inward = -vec2(side)*delta/max(d,0.0001);
    // The mask packs depth in the remainder below the flow code.
    bool shallow = flow >= 0 ? (255-wet)%3 == 2 :
        (vliReadSourceVoxel(wc-ivec3(0,1,0)) & 3u) == 1u;
    float pixel = exp2(lod)*cam.waterFftParams.x/512.0;
    wash = swellWash(swell,d,inward,shallow ? 1.20 : 0.95,pixel,pos.xz,swellTimeSeconds())
         *(1.0-smoothstep(78.0,120.0,distanceToEye));
    vec2 bend = inward*wash*0.095*fade;
    return normalize(n+vec3(bend.x,0,bend.y));
}

float waterWakeAir(vec2 p)
{
    vec2 uv = (p-cam.waterSimSurfaceAndOrigin.yz)/(512.0*cam.waterSimSurfaceAndOrigin.w);
    vec2 edge = min(uv,1.0-uv);
    float fade = smoothstep(0.0,0.12,min(edge.x,edge.y));
    if(fade <= 0.0) return 0.0;
    return fade*textureLod(waterSimulationState,vec3(uv,float(cam.waterSimState.x)),0.0).b;
}

// Intersect the eye ray with small ballistic beads. Launch cells stay fixed
// in world space, so camera movement never reseeds the spray.
#include "crest_spray.glsl"

vec3 waterFoamLight(vec3 color,vec3 sun,float spray)
{
    const vec3 luma = vec3(0.2126,0.7152,0.0722);
    float day = smoothstep(-0.10,0.23,getTimeDrivenSunElevation());
    float lit = smoothstep(0.001,0.034,dot(color+sun,luma));
    float ambient = max(lit*mix(0.035,0.68,day),min(0.85,1.65*dot(color,luma)));
    float radiance = ambient+0.92*dot(sun,luma);
    return  vec3(0.98,0.995,1.0)*radiance*(1.0+0.28*spray);
}

#ifndef WATER_WHITECAPS_S171_OPT
#define WATER_WHITECAPS_S171_OPT 1
#endif
vec3 waterWhitecaps(vec3 color, vec3 pos, vec3 eyeDir, float dist, float wash,
                    vec2 waveFoam, float lod, vec4 swell, vec2 crestPos, float waveScale, vec3 sun)
{
#if WATER_WHITECAPS_S171_OPT
    if(cam.waterWaveShapeParams.y <= 0.0 && (cam.waterWaveShapeParams.w <= 1.0 || dist >= 54.0)) return color;
#endif
    float cap = waveFoam.x;
    float wakeCap=0.;
    vec2 wind = windDirXZ();
    if(cam.waterWaveShapeParams.y>0.0 && dist < 16.0 && cam.waterSimState.y != 0u && cam.waterSimSurfaceAndOrigin.w > 0.0 &&
       abs(pos.y - cam.waterSimSurfaceAndOrigin.x) < 0.65 && cam.waterWaveParams.y > 0.0)
    {
        float wakeGain = (1.0-smoothstep(9.0,16.0,dist))*min(cam.waterWaveParams.y,1.0);
        float mask=waterWakeAir(pos.xz)*wakeGain;
        if(mask>.105){
            float clock=uintBitsToFloat(cam.padding);
            vec2 uv=pos.xz+.037*swell.yz;
            vec2 clump=fallField(uv*11.+vec2(clock*.47,-clock*.31));
            vec2 fleck=fallField(uv*52.+clump*.82+clock*.54);
            float density=min(mask,.72)+.38*clump.x+.32*fleck.x+.14*fleck.y+
                          .31*fallField(uv*4.2-clock*.72).x;
            wakeCap=.79*smoothstep(.10,.5,mask)*smoothstep(.52,.93,density);
        }
    }
    float t = swellTimeSeconds();
    float sprayGain = clamp((cam.waterWaveShapeParams.w-1.0)*0.2,0.0,2.0);
    // A convex crest can be flat at the apex. Evaluate the tuft independently
    // of the legacy steep-front gate, without increasing spray or shore wash.
    float projection=float(rtLaunchSize().y)/(2.0*max(tan(cam.cameraParams.z*0.5),0.05));
    float tuft=crestTuft(crestPos,swell,t,swellFootprint(dist,projection,eyeDir.y),
                         swellSpacing(),wind,waveScale);
    if(max(max(cap,max(wakeCap,wash)),tuft)<0.0001 && waveFoam.y*sprayGain<0.008) return color;
    float spray = waterCrestSpray(pos.xz,crestPos,swell.x,eyeDir,dist,wind,t,
                                  waveFoam.y*sprayGain,projection,waveScale,swellSpacing());
    if(max(max(cap,max(wakeCap,wash)),max(tuft,spray)) < 0.0001) return color;
    // When the lace becomes subpixel resolve to its mean coverage.
    float pixel = exp2(lod)*cam.waterFftParams.x/512.0;
    float lace = cam.waterWaveShapeParams.y>0.0 ? swellLace(crestPos,pos.xz,wind,t,pixel,swell,cap,wash) : 0.0;
    float coverage = clamp(max(max(lace,tuft),wakeCap)*cam.waterWaveShapeParams.y,0.0,1.0);
    coverage += (1.0-coverage)*spray;
    // Diffuse scattering replaces part of the transmitted radiance. Keep
    // shadows and highlights, but avoid painting saturated sun tint on water.
#if WATER_WHITECAPS_S171_OPT
    vec3 sunRad = (max(sun.r, max(sun.g, sun.b)) > 1.0e-6)
        ? (sun * getTimeDrivenSkyLightColorRaw() * getTimeDrivenSkyLightRadianceScale())
        : vec3(0.0);
    vec3 foam = waterFoamLight(color,sunRad,spray);
#else
    vec3 foam = waterFoamLight(color,sun,spray);
#endif
    return mix(color,foam+0.035*color,coverage);
}

// The reflection walker suppresses both celestial disks. Restore a finite,
// bounded lobe using its actual reflection direction and the existing shadow.
vec3 waterCelestialGlint(vec3 reflected, vec3 lightDir, vec3 visibility,
                         float fresnel, float rain, float farWater)
{
    float alignment = dot(reflected, lightDir);
    if(alignment < 0.975 || lightDir.y <= 0.01 ||
       max(visibility.x, max(visibility.y, visibility.z)) <= 0.0) return vec3(0.0);
    float elevation = getTimeDrivenSunElevation();
    bool moon = elevation < 0.0;
    float phase = moon ? skyModelMoonPhaseDim(cam.sssParams.z, 0.0) : 1.0;
    float twilight = moon ? 1.0 - smoothstep(-0.10, -0.015, elevation)
                          : smoothstep(0.0, 0.08, elevation);
    float spread = 1.0 + 2.5 * rain + 1.6 * farWater;
    float d = max(1.0 - alignment, 0.0) / spread;
    float lobe = (0.80 * exp2(-d * 1220.0) + 0.20 * exp2(-d * 310.0)) / spread;
    vec3 light = getTimeDrivenSkyLightColorRaw() * getTimeDrivenSkyLightRadianceScale();
    float energy = min(fresnel, 0.38) * lobe * phase * twilight *
        (moon ? 4.2 : 1.65) * (1.0 - 0.92 * rain);
    return visibility * min(light * energy, vec3(moon ? 0.045 : 0.75));
}

// Primary-water direct sun response.  The visibility query is intentionally
// shared with opaque sunlight: water under a roof, cliff, or opaque canopy
// receives no GGX sun glint.  Water-body scattering remains solely on the
// established transmitted-water path, where it has real optical distance.
//
// 2026-10-22: the caller now owns that one visibility trace (sunTransmittance)
// and hands the same result to the water-mirror sky gate, so a shadowed water
// pixel still costs a single sun-transmittance march.
// 2026-11-20 Remix 核心对齐（用户定档："除水面波浪外按 RTX Remix 来，
// 只抄核心不换外观"）。
//
// Remix 的水面**没有粗糙度**：TranslucentSurfaceMaterial 的
// translucentSurfaceMaterialInteractionGetLobeInformation 把
// specularReflectionDirac 写死 true（注释：除非以后给玻璃加 roughness），
// 反射增益就是外表面 Fresnel（brdf.slangh:226
// F = F0 + (1-F0)*(1-v·h)^5，水的 F0≈0.02），反射只吃场景辐亮度、
// 不采任何焦散图。
//
// 我们旧实现这里是 GGX(perceptualRoughness=0.12) 的宽高光瓣：D 峰值
// 1/(π α²) ≈ 1.5e3，掠射时 F→1，而且它还叠在镜面反射 walker 已经带回的
// 日盘/日冕之上（同一份太阳算了两遍）⇒ 近水那片"莫名其妙的反射白光"。
// 拨回 0 可逐位回旧 GGX 档做 A/B。
const int WATER_SURFACE_SUN_MODEL = 1;
const float WATER_SURFACE_SUN_ROUGHNESS = 0.12;
// dirac 瓣本身是 delta，单样本会退化成闪烁，所以给一个有限张角：
// ±12°（cos≈0.978），与 rmiss 里日冕 pow(sunDot,64) 的 ±8° 同量级，
// 保证波面把太阳打散之后仍能连成一条而不是散点。
const float WATER_SURFACE_SUN_APERTURE_COS = 0.978;

// T1: isolate only the additive solar glint on primary and LOD water.
#ifndef WATER_SURFACE_SUN_GLINT
#define WATER_SURFACE_SUN_GLINT 0
#endif

vec3 evaluatePrimaryWaterSunLighting(
    vec3 waterSurfacePosition,
    vec3 waterNormal,
    vec3 viewDirection,
    vec3 sunDirection,
    vec3 sunTransmittance
)
{
#if !WATER_SURFACE_SUN_GLINT
    return vec3(0.0);
#else
    const float WATER_F0 = 0.0200593;

    vec3 N = normalize(waterNormal);
    vec3 V = normalize(viewDirection);
    vec3 L = normalize(sunDirection);

    float NdotL = max(dot(N, L), 0.0);
    float NdotV = max(dot(N, V), 0.0);

    // This is an explicit sun term, not moonlight or sky reflection.
    if(L.y <= 0.0 || NdotL <= 0.0 || NdotV <= 0.0)
    {
        return vec3(0.0);
    }

    // Trace result computed by the caller from this same surface point.  It is
    // zero behind opaque blockers and retains any existing glass filtering.
    if(max(sunTransmittance.r, max(sunTransmittance.g, sunTransmittance.b)) <= 0.0)
    {
        return vec3(0.0);
    }

    vec3 sunRadiance =
        getTimeDrivenSkyLightColor() *
        3.2 *
        getTimeDrivenSkyLightRadianceScale() *
        sunTransmittance *
        c3CloudSunTransmittance(waterSurfacePosition + N * 0.035, L);

    vec3 H = normalize(V + L);
    float VdotH = max(dot(V, H), 0.0);
    float F = fresnelSchlickScalar(VdotH, WATER_F0);

    if(WATER_SURFACE_SUN_MODEL == 1)
    {
        // Remix dirac 反射瓣：镜面方向落在太阳（+日冕）张角内才可见，
        // 权重就是 Fresnel，没有 D/G 项。
        vec3 R = normalize(reflect(-V, N));
        float sunAlignment = dot(R, L);
        if(sunAlignment <= WATER_SURFACE_SUN_APERTURE_COS)
        {
            return vec3(0.0);
        }
        float aperture = smoothstep(
            WATER_SURFACE_SUN_APERTURE_COS,
            1.0,
            sunAlignment);
        return sunRadiance * F * aperture;
    }

    float D = distributionGGX(N, H, WATER_SURFACE_SUN_ROUGHNESS);
    float G = geometrySmith(N, V, L, WATER_SURFACE_SUN_ROUGHNESS);
    vec3 sunSpecular =
        sunRadiance *
        ((D * G * F) / max(4.0 * NdotV * NdotL, 1.0e-4)) *
        NdotL;

    return sunSpecular;
#endif
}


// =====================================================
// Glass is a mirror and a filter -- not an emitter (2026-09-25)
//
// An earlier revision gave a lit pane an area-light term of its own:
// sunRadiance * |N.L| / PI, added at every pane hit so a room would pick up
// the daylight arriving through the sheet.  That model is wrong for smooth
// glass, and it is removed here.
//
// A pane is not a Lambertian emitter.  It re-radiates along the MIRROR
// direction and not over a hemisphere: the daylight a room receives through a
// window is the OUTDOOR WORLD seen straight through the sheet -- sunlit
// ground, a wall, the sky -- carried by the regular-transmission lobe.  The
// bounce traversal gets exactly that for free as soon as it continues through
// the pane with the dye applied (see the glass branch in the bounce loop).
// An emitter term would count the same daylight a second time, from a
// direction the glass never sends it.
//
// What the pane does own is the ~4% specular reflection of its two surfaces.
// The same bounce branch now handles that with the same thin-sheet factor
// pair the camera path uses, so reflection and transmission of one pane
// cannot drift between the two paths.
// =====================================================
// =============================================================================
// BSDF 标定表（唯一来源，2026-10-29 合并）
//
// 为什么集中：这些数此前散落在一个太阳求值点、一个动态光源路径、两个本地光
// 循环和两处 GI 吞吐里。改其中一处 BRDF 就要手工回来重标另外几处 —— 历史上
// 已经发生过漏改（PBR-1B 把 Lambert 换成 Burley 时只保留旧的 1.2，注释里写着
// "preserve that exact baseline"）。
//
// 现在**只在这里改**：任何求值点禁止再写裸数字。
//
// ⚠ 它们不是物理量，是美术标定基线。改数值等于改画面亮度，必须做 A/B。
// =============================================================================
const float BSDF_SUN_DIFFUSE_SCALE         = 1.0;   // 统一物理直射标尺
const float BSDF_LOCAL_DIFFUSE_SCALE       = 0.92;  // 本地光 / 动态光源漫反射
const float BSDF_LOCAL_SPECULAR_SCALE      = 0.28;  // 本地光 / 动态光源镜面
const float BSDF_LOCAL_DIFFUSE_SOFTEN      = 0.45;  // 保留历史值（当前无调用点）
const float BSDF_LOCAL_MIN_SPEC_ROUGHNESS  = 0.35;  // 动态光源镜面波瓣展宽下限
const float BSDF_GI_THROUGHPUT_SCALE       = 0.7;   // GI 每跳吞吐
const float BSDF_GI_RESULT_SCALE           = 1.26;  // 间接光结果倍率

struct BsdfTerms
{
    vec3 F;         // Fresnel(VdotH)
    vec3 kD;        // (1 - F) * (1 - metallic)
    vec3 specular;  // D * G * F / (4 * NdotV * NdotL)，可选多散射补偿
};

// =============================================================================
// 唯一的 GGX 微表面求值点（2026-10-29 合并）
//
// 合并前这段 D/G/F 在 7 处逐字重复：太阳 helper、动态光源、本地光面采样、
// 主命中太阳、远场 LOD、水面/玻璃镜面、GI 弹射。任何一处改了 G 的近似或
// 分母下限，其余六处都会静默分叉。
//
// 返回**未乘**光源、未乘余弦、未乘美术标定的原始项。diffuse 模型由调用点决定：
//   Lambert        : terms.kD * albedo * NdotL
//   Burley         : terms.kD * albedo * evaluateBurleyDiffuseAngular(...)  （已含 NdotL）
// 这三种模型并存是历史标定，统一它们等于改画面，不属于本次重构。
// =============================================================================
BsdfTerms evalBSDFTerms(
    vec3 N,
    vec3 V,
    vec3 L,
    vec3 f0,
    float metallic,
    float roughness,
    float NdotV,
    bool multiscatter,
    int f0MetalCode
)
{
    // NdotV 必须由调用点传入：合并前各处的下限不同（helper / 本地光 / 远场是
    // 0.0，动态光与主命中太阳是 1.0e-4）。统一成任一个都会让掠射面整块变亮或
    // 变暗，而相邻方块法线不同 ⇒ 方块之间出现分界线。
    float NdotL =
        max(dot(N, L), 0.0);

    vec3 H =
        normalize(V + L);

    float VdotH =
        max(dot(V, H), 0.0);

    // 2026-12-05：230..237 走精确导体 Fresnel；其余（含 f0MetalCode < 0
    // 的"未知材质"调用点）保持旧 Schlick，逐位回退。
    vec3 F =
        fresnelConductorOrSchlick(VdotH, f0, f0MetalCode);

    float D =
        distributionGGX(N, H, roughness);

#ifndef BSDF_HEIGHT_CORRELATED_SMITH
#define BSDF_HEIGHT_CORRELATED_SMITH 1
#endif
#if BSDF_HEIGHT_CORRELATED_SMITH
    float visTerm =
        visibilitySmithGGXCorrelated(NdotV, NdotL, roughness);

    vec3 specular =
        D * visTerm * F;
#else
    float G =
        geometrySmith(N, V, L, roughness);

    vec3 specular =
        (D * G * F) /
        max(4.0 * NdotV * NdotL, 1.0e-4);
#endif

    if(multiscatter)
    {
        specular *=
            multiscatterEnergyCompensation(f0, roughness);
    }

    BsdfTerms terms;
    terms.F = F;
    terms.kD = (vec3(1.0) - F) * (1.0 - metallic);
    terms.specular = specular;
    return terms;
}

// =============================================================================
// 2026-12-06 Material Physics Upgrade Suite (Pure ALU, 0 Local Arrays, 0 Payload Growth)
// =============================================================================

#ifndef ORION_SUBMERGED_MATERIAL_PHYSICS
#define ORION_SUBMERGED_MATERIAL_PHYSICS 1
#endif
#ifndef ORION_MATERIAL_SHEEN
#define ORION_MATERIAL_SHEEN 1
#endif
#ifndef ORION_THIN_FILM_IRIDESCENCE
#define ORION_THIN_FILM_IRIDESCENCE 1
#endif
#ifndef ORION_MICROFACET_GLINTS
#define ORION_MICROFACET_GLINTS 1
#endif
#ifndef ORION_ANISOTROPIC_GGX
#define ORION_ANISOTROPIC_GGX 1
#endif
#ifndef ORION_BLACKBODY_EMISSION
#define ORION_BLACKBODY_EMISSION 1
#endif
#ifndef ORION_DYNAMIC_SNOW_FROST
#define ORION_DYNAMIC_SNOW_FROST 1
#endif
#ifndef ORION_LOCAL_POM_SELF_SHADOW
#define ORION_LOCAL_POM_SELF_SHADOW 1
#endif

// ---- Item 12: Submerged Dielectric F0 & Internal Light Trapping ----
// Water(1.333) -> Solid interface drops F0 dramatically (e.g. rock 0.04 -> 0.0035)
// and increases saturation/darkening on porous/rough submerged stone & sand.
vec3 computeSubmergedDielectricF0(vec3 airF0)
{
    const vec3 s = sqrt(clamp(airF0, vec3(1.0e-4), vec3(0.95)));
    const vec3 n = (vec3(1.0) + s) / max(vec3(1.0) - s, vec3(0.05));
    const vec3 num = n - vec3(1.333);
    const vec3 den = n + vec3(1.333);
    return clamp((num * num) / max(den * den, vec3(1.0e-5)), vec3(0.0005), airF0);
}

vec3 computeSubmergedAlbedo(vec3 albedo, float roughness)
{
    const float trapStrength = mix(0.08, 0.24, clamp(roughness, 0.0, 1.0));
    return mix(albedo, pow(max(albedo, vec3(1.0e-4)), vec3(1.22)) * 0.88, trapStrength);
}

// ---- Item 9: Anisotropic GGX BRDF (Burley 2012 / Filament, 0 arrays) ----
void buildAxisAlignedTangentFrame(vec3 N, out vec3 T, out vec3 B)
{
    // Align tangent to block world axes so brushed metal & wood grain stay coherent.
    const vec3 refAxis = (abs(N.y) < 0.72) ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
    T = normalize(cross(refAxis, N));
    B = cross(N, T);
}

#ifndef ORION_ANISO_TRUE_METAL_ONLY
// 2026-12-25: Restrict brushed-metal anisotropy to physical LabPBR conductors
// (230..237: iron, gold, aluminum, chrome, copper, lead, platinum, silver) so
// gemstones/blocks encoded as generic metal (238..255, e.g. lapis_block) are
// not artificially streaked along world axes at grazing angles.
#define ORION_ANISO_TRUE_METAL_ONLY 1
#endif

float computeSurfaceAnisotropy(float metallic, float roughness, float f0Max, float porosity, int f0MetalCode)
{
    // Brushed metals (iron, aluminum, chrome, copper, gold) in mid roughness [0.10..0.58]
#if ORION_ANISO_TRUE_METAL_ONLY
    const bool brushedMetalEligible =
        (f0MetalCode >= 230 && f0MetalCode <= 237) ||
        (f0MetalCode < 0 && f0Max >= 0.45);
    const float metalMask = (brushedMetalEligible ? clamp(metallic, 0.0, 1.0) : 0.0) *
        smoothstep(0.06, 0.16, roughness) *
        (1.0 - smoothstep(0.48, 0.72, roughness));
#else
    const float metalMask = clamp(metallic, 0.0, 1.0) *
        smoothstep(0.06, 0.16, roughness) *
        (1.0 - smoothstep(0.48, 0.72, roughness));
#endif
    // Subtle wood-grain / woven dielectric anisotropy for semi-rough non-mirror surfaces
    const float woodMask = (1.0 - clamp(metallic, 0.0, 1.0)) *
        smoothstep(0.22, 0.40, roughness) *
        (1.0 - smoothstep(0.68, 0.88, roughness)) *
        smoothstep(0.02, 0.06, f0Max) *
        (1.0 - smoothstep(0.09, 0.14, f0Max)) *
        clamp(porosity * 1.4, 0.0, 1.0);
    return clamp(metalMask * 0.48 + woodMask * 0.24, 0.0, 0.65);
}

float computeSurfaceAnisotropy(float metallic, float roughness, float f0Max, float porosity)
{
    return computeSurfaceAnisotropy(metallic, roughness, f0Max, porosity, -1);
}

void computeAnisoRoughnessAlphas(float roughness, float anisotropy, out float ax, out float ay)
{
    const float a = max(roughness * roughness, 0.0025);
    const float aspect = sqrt(max(1.0 - 0.9 * clamp(anisotropy, -0.95, 0.95), 0.05));
    ax = clamp(a / aspect, 0.0025, 1.0);
    ay = clamp(a * aspect, 0.0025, 1.0);
}

float distributionGGXAniso(vec3 N, vec3 T, vec3 B, vec3 H, float ax, float ay)
{
    const float NdotH = max(dot(N, H), 0.0);
    const float TdotH = dot(T, H);
    const float BdotH = dot(B, H);
    const float a2 = ax * ay;
    const vec3 v = vec3(ay * TdotH, ax * BdotH, a2 * NdotH);
    const float v2 = dot(v, v);
    const float w2 = a2 / max(v2, 1.0e-7);
    return a2 * w2 * w2 * (1.0 / PI);
}

float visibilitySmithGGXCorrelatedAniso(
    float NdotV, float NdotL,
    float TdotV, float BdotV,
    float TdotL, float BdotL,
    float ax, float ay
)
{
    const float lambdaV = NdotL * length(vec3(ax * TdotV, ay * BdotV, NdotV));
    const float lambdaL = NdotV * length(vec3(ax * TdotL, ay * BdotL, NdotL));
    return 0.5 / max(lambdaV + lambdaL, 1.0e-5);
}

// ---- Item 5: Charlie Sheen / Fabric & Moss Retro-Grazing Lobe ----
float computeSheenWeight(
    float roughness,
    float metallic,
    float f0Max,
    float porosity,
    bool isFoliage,
    float wetness
)
{
    if(metallic > 0.25)
    {
        return 0.0;
    }
    const float dryMask = 1.0 - clamp(wetness * 1.5, 0.0, 1.0);
    const float roughMask = smoothstep(0.50, 0.78, roughness);
    const float lowF0Mask = 1.0 - smoothstep(0.05, 0.09, f0Max);
    const float fibrousMask = isFoliage
        ? 0.72
        : clamp(smoothstep(0.35, 0.85, porosity) * 0.85 + roughMask * lowF0Mask * 0.25, 0.0, 1.0);
    return clamp(dryMask * roughMask * lowF0Mask * fibrousMask, 0.0, 0.85);
}

vec3 evalCharlieSheen(
    vec3 N,
    vec3 V,
    vec3 L,
    vec3 albedo,
    float sheenWeight,
    float sheenRoughness,
    out float baseDiffuseScale
)
{
    baseDiffuseScale = 1.0;
    if(sheenWeight <= 0.01)
    {
        return vec3(0.0);
    }
    const float NdotL = max(dot(N, L), 0.0);
    const float NdotV = max(dot(N, V), 1.0e-4);
    if(NdotL <= 0.0)
    {
        return vec3(0.0);
    }
    const vec3 H = normalize(V + L);
    const float NdotH = clamp(dot(N, H), 0.0, 1.0);
    const float alpha = max(sheenRoughness * sheenRoughness, 0.12);
    const float invR = 1.0 / alpha;
    const float sin2h = max(1.0 - NdotH * NdotH, 0.0078125);
    const float D = (2.0 + invR) * pow(sin2h, invR * 0.5) / (2.0 * PI);
    const float Vterm = 1.0 / max(4.0 * (NdotL + NdotV - NdotL * NdotV), 0.08);
    // Tint sheen toward a lifted, slightly desaturated version of albedo (wool/moss fibers).
    const float luma = dot(albedo, vec3(0.2126, 0.7152, 0.0722));
    const vec3 sheenColor = mix(vec3(max(luma, 0.18)), min(albedo * 1.35 + vec3(0.12), vec3(1.0)), 0.55);
    // Conservative energy-preserving scaling of underlying diffuse
    const float grazing = pow(1.0 - NdotV, 2.0);
    baseDiffuseScale = 1.0 - clamp(sheenWeight * (0.12 + 0.16 * grazing), 0.0, 0.30);
    return min(sheenColor * (D * Vterm * NdotL * sheenWeight * 0.45), vec3(0.65));
}

// ---- Item 6: Thin-Film Iridescence (Belcour & Barla 2017 Analytic Airy) ----
// Modulates Fresnel reflectance with spectral interference for oxidized copper,
// wet dark obsidian/oil films, and high-IOR crystal/gemstones (0 local arrays).
vec3 evalAiryIridescenceTint(float cosThetaI, float filmThicknessNm, float filmIor)
{
    const float sinT2 = (1.0 - cosThetaI * cosThetaI) / max(filmIor * filmIor, 1.0);
    const float cosT = sqrt(max(0.0, 1.0 - sinT2));
    // Optical path difference in nanometers
    const float opd = 2.0 * filmIor * filmThicknessNm * cosT;
    // Constructive/destructive phase at RGB reference wavelengths (650, 510, 475 nm)
    const vec3 phase = (6.2831853 * opd) / vec3(650.0, 510.0, 475.0);
    // First-order coherence damping (high thicknesses wash out toward white)
    const float damp = exp(-0.0000018 * opd * opd);
    return clamp(vec3(0.5) + 0.5 * cos(phase) * damp, vec3(0.0), vec3(1.0));
}

void computeThinFilmParams(
    vec3 worldPos,
    vec3 albedo,
    float roughness,
    float metallic,
    int f0MetalCode,
    float wetness,
    out float filmWeight,
    out float filmThicknessNm,
    out float filmIor
)
{
    filmWeight = 0.0;
    filmThicknessNm = 380.0;
    filmIor = 1.38;

    const float smoothEnough = 1.0 - smoothstep(0.18, 0.48, roughness);
    if(smoothEnough <= 0.01)
    {
        return;
    }

    // Smooth low-frequency world-space film thickness variation (no sharp grid seams)
    const float varWave =
        0.5 + 0.5 * sin(worldPos.x * 1.37 + worldPos.z * 0.91 + sin(worldPos.y * 1.13 + worldPos.x * 0.43));

    // 1) Oxidized copper (LabPBR 234) or wet metals -> subtle iridescent oxide/oil film
    if(f0MetalCode == 234)
    {
        filmWeight = smoothEnough * (0.28 + 0.25 * clamp(wetness, 0.0, 1.0));
        filmThicknessNm = mix(270.0, 490.0, varWave);
        filmIor = 1.55;
    }
    else if(metallic > 0.5 && wetness > 0.15)
    {
        filmWeight = smoothEnough * clamp((wetness - 0.15) * 0.55, 0.0, 0.38);
        filmThicknessNm = mix(300.0, 560.0, varWave);
        filmIor = 1.38;
    }
    // 2) High-IOR gemstones / diamond / amethyst (LabPBR dielectric code 23..64, F0 0.09..0.25)
    else if(metallic < 0.5 && f0MetalCode >= 23 && f0MetalCode <= 64)
    {
        filmWeight = smoothEnough * 0.36;
        filmThicknessNm = mix(310.0, 540.0, varWave);
        filmIor = 1.62;
    }
    // 3) Wet dark smooth stone / obsidian -> subtle oil-sheen iridescence
    else if(metallic < 0.5 && wetness > 0.40)
    {
        const float luma = dot(albedo, vec3(0.2126, 0.7152, 0.0722));
        const float darkMask = 1.0 - smoothstep(0.05, 0.16, luma);
        filmWeight = smoothEnough * darkMask * clamp((wetness - 0.40) * 0.75, 0.0, 0.34);
        filmThicknessNm = mix(280.0, 580.0, varWave);
        filmIor = 1.42;
    }
}

vec3 applyThinFilmFresnel(
    vec3 baseF,
    float cosTheta,
    float filmWeight,
    float filmThicknessNm,
    float filmIor
)
{
    if(filmWeight <= 0.01)
    {
        return baseF;
    }
    const vec3 irid = evalAiryIridescenceTint(clamp(cosTheta, 0.0, 1.0), filmThicknessNm, filmIor);
    const vec3 filmMod = mix(vec3(0.45), vec3(1.45), irid);
    return clamp(mix(baseF, baseF * filmMod + irid * (0.04 * (1.0 - baseF)), filmWeight), vec3(0.0), vec3(1.0));
}

// ---- Item 7: Procedural Microfacet Glints (Snow, Quartz Sand, Crystals) ----
// Deterministic 3D micro-grain hash (0 arrays, distance-faded to stay DLSS-RR clean).
vec3 glintHash33(uvec3 p)
{
    uvec3 h = p * uvec3(1597334677u, 3812015801u, 2798796415u);
    h = (h ^ (h.yzx >> 16u)) * 0x7feb352du;
    h = (h ^ (h.zxy >> 15u)) * 0x846ca68bu;
    h ^= h >> 16u;
    return vec3(h >> 8u) * (1.0 / 16777216.0);
}

float evalMicrofacetGlintLayer(vec3 worldPos, vec3 N, vec3 H, float density)
{
    const ivec3 cell = ivec3(floor(worldPos * density));
    const vec3 rnd = glintHash33(uvec3(cell));
    // Sparse micro-crystals (~18% of grains act as crisp mirror facets)
    if(rnd.z > 0.22)
    {
        return 0.0;
    }
    vec3 T, B;
    buildAxisAlignedTangentFrame(N, T, B);
    const float phi = rnd.x * 6.2831853;
    const float tilt = sqrt(rnd.y) * 0.42;
    const vec3 microN = normalize(N + (T * cos(phi) + B * sin(phi)) * tilt);
    const float align = max(dot(microN, H), 0.0);
    // Tight facet sparkle lobe
    const float p2 = align * align;
    const float p4 = p2 * p2;
    const float p16 = p4 * p4 * p4 * p4;
    const float p64 = p16 * p16 * p16 * p16;
    const float p256 = p64 * p64 * p64 * p64;
    return p256 * p256;
}

vec3 evalMicrofacetGlints(
    vec3 worldPos,
    vec3 N,
    vec3 V,
    vec3 L,
    vec3 albedo,
    float roughness,
    float metallic,
    int f0MetalCode,
    float camDist,
    float snowCover
)
{
    const float distFade = 1.0 - smoothstep(10.0, 28.0, camDist);
    if(distFade <= 0.01)
    {
        return vec3(0.0);
    }
    const float NdotL = max(dot(N, L), 0.0);
    if(NdotL <= 0.02)
    {
        return vec3(0.0);
    }

    const float cMax = max(albedo.r, max(albedo.g, albedo.b));
    const float cMin = min(albedo.r, min(albedo.g, albedo.b));
    const float sat = (cMax > 1.0e-4) ? ((cMax - cMin) / cMax) : 0.0;
    const float luma = dot(albedo, vec3(0.2126, 0.7152, 0.0722));

    // 1) Natural snow (bright, low saturation, rough, upward-ish) + dynamic snow cover
    const float naturalSnow =
        smoothstep(0.62, 0.80, luma) *
        (1.0 - smoothstep(0.08, 0.22, sat)) *
        smoothstep(0.45, 0.75, roughness) *
        smoothstep(0.35, 0.75, N.y) *
        (1.0 - metallic);
    const float snowMask = max(naturalSnow, snowCover);

    // 2) Quartz sand (warm beige/yellow, rough, upward-ish)
    const float sandMask =
        smoothstep(0.38, 0.58, luma) *
        (1.0 - smoothstep(0.68, 0.82, luma)) *
        smoothstep(0.14, 0.30, sat) *
        (1.0 - smoothstep(0.45, 0.65, sat)) *
        step(albedo.b, albedo.r * 0.82) *
        smoothstep(0.55, 0.82, roughness) *
        smoothstep(0.45, 0.80, N.y) *
        (1.0 - metallic) * 0.55;

    // 3) High-IOR crystals / ore facets
    const float crystalMask =
        (metallic < 0.5 && f0MetalCode >= 23 && f0MetalCode <= 64)
            ? (1.0 - smoothstep(0.10, 0.45, roughness)) * 0.75
            : 0.0;

    const float mask = clamp(max(snowMask, max(sandMask, crystalMask)), 0.0, 1.0);
    if(mask <= 0.02)
    {
        return vec3(0.0);
    }

    const vec3 H = normalize(V + L);
    const float lodBlend = smoothstep(5.0, 16.0, camDist);
    const float gNear = evalMicrofacetGlintLayer(worldPos, N, H, 22.0);
    const float gMid  = evalMicrofacetGlintLayer(worldPos, N, H, 11.0);
    const float glint = mix(gNear, gMid, lodBlend) * mask * distFade * NdotL;
    if(glint <= 1.0e-4)
    {
        return vec3(0.0);
    }
    // Snow glints cool ice-blue/white; sand/crystal glints warm/tinted
    const vec3 glintTint = mix(
        mix(vec3(1.0, 0.96, 0.86), albedo * 0.5 + vec3(0.5), step(0.1, crystalMask)),
        vec3(0.92, 0.97, 1.08),
        snowMask
    );
    return min(glintTint * (glint * 1.45), vec3(1.6));
}

// ---- Item 14: Physical Blackbody Radiation Curve (Kelvin -> Linear RGB) ----
vec3 evalBlackbodyLinearRGB(float kelvin)
{
    const float t = clamp(kelvin, 900.0, 6500.0) * 0.01;
    float r = 1.0;
    float g = 1.0;
    float b = 1.0;
    if(t <= 66.0)
    {
        r = 1.0;
        g = clamp((99.4708025861 * log(max(t, 1.0)) - 161.1195681661) / 255.0, 0.0, 1.0);
        if(t <= 19.0)
        {
            b = 0.0;
        }
        else
        {
            b = clamp((138.5177312231 * log(max(t - 10.0, 1.0)) - 305.0447927307) / 255.0, 0.0, 1.0);
        }
    }
    // sRGB -> linear approximation (gamma 2.2)
    return pow(vec3(r, g, b), vec3(2.2));
}
