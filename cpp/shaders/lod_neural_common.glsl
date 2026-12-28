// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef LOD_NEURAL_COMMON_GLSL
#define LOD_NEURAL_COMMON_GLSL

// ============================================================================
// Orion Built-in Far-Field LOD — Online-Trained Neural Radiance Cache (NRC-LOD)
//
// Pure Vulkan 1.3 Compute, ZERO local arrays (funcArr=0), ZERO atomic float ext.
// Parameter layout in `nnWeights.w[]` (total = 17,696 floats = ~69 KB):
//   [0    ..   479] : W0 (24 x 20 = 480)
//   [480  ..   503] : b0 (24)
//   [504  ..  1079] : W1 (24 x 24 = 576)
//   [1080 ..  1103] : b1 (24)
//   [1104 ..  1295] : W2 (8  x 24 = 192)
//   [1296 ..  1303] : b2 (8)
//   [1304 ..  1311] : pad (8)
//   [1312 ..  9503] : Hash L0 (4096 x 2 = 8,192, cell=32 blocks)
//   [9504 .. 17695] : Hash L1 (4096 x 2 = 8,192, cell=8 blocks)
// ============================================================================

#define LOD_NN_IN_DIM           20u
#define LOD_NN_HID_DIM          24u
#define LOD_NN_OUT_DIM          8u
#define LOD_NN_MLP_PARAMS       1312u
#define LOD_NN_HASH_LEVEL_SLOTS 4096u
#define LOD_NN_HASH_L0_BASE     1312u
#define LOD_NN_HASH_L1_BASE     9504u
#define LOD_NN_HASH_SIZE        16384u
#define LOD_NN_TOTAL_PARAMS     17696u
#define LOD_NN_GRAD_SCALE       16384.0
#define LOD_NN_OUT_SCALE        0.75

#ifdef LOD_NN_NEED_EVAL

// Use the existing direct-label acceptance bounds for the whole head.
// log([0.45, 2.4]) fits inside [-1, 1], so neither endpoint needs
// a saturated sigmoid. A zero logit remains neutral (gain 1).
const float LOD_NN_DIRECT_MIN = 0.45;
const float LOD_NN_DIRECT_MAX = 2.4;
const float LOD_NN_DIRECT_LOG_SPAN = 2.0;

float lodNnEncodeDirectGain(float gain)
{
    return 0.5 + log(clamp(gain, LOD_NN_DIRECT_MIN, LOD_NN_DIRECT_MAX))
               / LOD_NN_DIRECT_LOG_SPAN;
}

float lodNnDecodeDirectGain(float value)
{
    return clamp(exp((value - 0.5) * LOD_NN_DIRECT_LOG_SPAN),
                 LOD_NN_DIRECT_MIN, LOD_NN_DIRECT_MAX);
}

#include "sky_model_common.glsl"
#include "sky_sun_common.glsl"
#include "sky_hillaire_lut.glsl"
#include "solar_radiance_common.glsl"

#ifdef LOD_NN_USE_SHARED_MLP
shared float s_mlpW[LOD_NN_MLP_PARAMS];
#define LOD_NN_MLP_READ(idx) s_mlpW[(idx)]
#else
#define LOD_NN_MLP_READ(idx) nnWeights.w[(idx)]
#endif

vec3 lodNnDecodeOctNormal(vec2 e01)
{
    vec2 f = e01 * 2.0 - 1.0;
    vec3 n = vec3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
    float t = clamp(-n.z, 0.0, 1.0);
    n.x += (n.x >= 0.0) ? -t : t;
    n.y += (n.y >= 0.0) ? -t : t;
    float lenSq = dot(n, n);
    return (lenSq > 1.0e-8) ? n * inversesqrt(lenSq) : vec3(0.0, 1.0, 0.0);
}

vec3 lodNnRayDir(ivec2 pixel, ivec2 extent, vec2 jitter)
{
    vec2 uv = (vec2(pixel) + vec2(0.5) + jitter) / vec2(max(extent, ivec2(1)));
    vec2 ndc = vec2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    vec4 tgt = cam.projInverse * vec4(ndc, 1.0, 1.0);
    vec3 viewTgt = abs(tgt.w) > 1.0e-6 ? tgt.xyz / tgt.w : tgt.xyz;
    float lenSq = dot(viewTgt, viewTgt);
    return lenSq > 1.0e-12
        ? normalize((cam.viewInverse * vec4(viewTgt * inversesqrt(lenSq), 0.0)).xyz)
        : vec3(0.0, 0.0, -1.0);
}

float lodNnSceneDistFromDepth(ivec2 pixel, ivec2 extent, float depthVal)
{
    if(depthVal <= 1.0e-5)
    {
        return 1.0e30;
    }
    vec2 uv = (vec2(pixel) + vec2(0.5)) / vec2(max(extent, ivec2(1)));
    vec2 ndc = vec2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    vec4 vp = cam.projInverse * vec4(ndc, depthVal, 1.0);
    if(abs(vp.w) <= 1.0e-6)
    {
        return 1.0e30;
    }
    return length(vp.xyz / vp.w);
}

void lodNnAerialParams(
    vec3 camPos,
    vec3 rayDir,
    float dist,
    sampler3D aerialLut,
    bool hasAerial,
    out float outT,
    out vec3 outInscatter)
{
    outT = 1.0;
    outInscatter = vec3(0.0);
    if(!hasAerial || abs(cam.weatherParams.z - 1.0) >= 0.25 || cam.waterSimState.w != 0u)
    {
        return;
    }
    float d = clamp(dist, 0.0, 16000.0);
    float aerialScale = (cam.atmoParams2.w > 0.5) ? max(cam.atmoParams1.y, 0.0) : 1.0;
    if(aerialScale <= 1.0e-4 || d <= 0.5)
    {
        return;
    }
    vec4 clip = cam.viewProj * vec4(camPos + rayDir * d, 1.0);
    vec2 ndc = (clip.w > 1.0e-5) ? (clip.xy / clip.w) : vec2(0.0);
    vec2 uv = clamp(vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5), vec2(0.001), vec2(0.999));
    float slice = skyHilApDistKmToSlice(d * 0.001);
    vec4 ap = textureLod(aerialLut, vec3(uv, slice), 0.0);
    float nearFade = smoothstep(0.0, 16.0, d);
    outT = mix(1.0, clamp(ap.a, 0.0, 1.0), nearFade);
    outInscatter = max(ap.rgb, vec3(0.0)) * nearFade;
}

vec3 lodNnLightDir()
{
    vec3 sunDir0 = sunDirection();
    if(sunDir0.y >= 0.0)
    {
        return sunDir0;
    }
    return moonEclipticDirectionAt(moonDecalPhase01(cam.historyParams.w, cam.sssParams.z));
}

#ifndef RT_SUN_MOON_HANDOVER_FIX
#define RT_SUN_MOON_HANDOVER_FIX 1
#endif

vec3 lodNnDirectSunRadiance(sampler2D transLut, bool hasTrans)
{
    float elevation = solarElevationOverworld();
#if RT_SUN_MOON_HANDOVER_FIX
    if(elevation <= 0.0) return vec3(0.0);
#else
    if(elevation <= -0.012) return vec3(0.0);
#endif
    SkyAtmoParams atmo = skyAtmoFromUbo(cam.atmoParams0, cam.atmoParams1, cam.atmoParams2);
    vec3 color = hasTrans
        ? solarDiskTransmittance(transLut, solarCameraRadius(), elevation)
        : skySunPhysicalBaseColor(elevation);
#if RT_SUN_MOON_HANDOVER_FIX
    color *= smoothstep(0.0, 0.016, elevation);
#endif
    // Keep the solar-only horizon cutoff. Moonlight is not a direct label.
    if(elevation >= 0.0) color += solarAuroraFill(elevation);
    float scale = solarClearScale(atmo.sunIrradianceTOA);
    if(elevation >= 0.0) scale *= solarWeatherFactor();
    return max(color * 3.2 * scale, vec3(0.0));
}

void lodNnAnalyticIndirect(
    vec3 N,
    vec3 lightDir,
    sampler2D skyScatLut,
    bool hasSkyScat,
    out vec3 outSkyGi,
    out vec3 outAmbientBase,
    out vec3 outBaseUnocc)
{
    bool isOverworld = abs(cam.weatherParams.z - 1.0) < 0.25;
    bool isNether = abs(cam.weatherParams.z - 2.0) < 0.25;
    bool isEnd = abs(cam.weatherParams.z - 3.0) < 0.25;

    if(isNether)
    {
        outSkyGi = vec3(0.24, 0.095, 0.06);
        outAmbientBase = vec3(0.035, 0.016, 0.010);
    }
    else if(isEnd)
    {
        outSkyGi = vec3(0.035, 0.025, 0.055);
        outAmbientBase = vec3(0.012, 0.010, 0.018);
    }
    else if(hasSkyScat)
    {
        vec3 upDir = normalize(mix(N, vec3(0.0, 1.0, 0.0), 0.70));
        upDir.y = max(upDir.y, 0.25);
        vec3 sunHemi = normalize(vec3(lightDir.x, max(lightDir.y, 0.38), lightDir.z));
        vec3 antiHemi = normalize(vec3(-lightDir.x, 0.36, -lightDir.z));
        float sunFaceMix = smoothstep(-0.30, 0.55, dot(N, lightDir));
        vec3 skyZenith = max(textureLod(skyScatLut, skyLutDirectionToUv(upDir), 0.0).rgb, vec3(0.0));
        vec3 skySunSide = max(textureLod(skyScatLut, skyLutDirectionToUv(sunHemi), 0.0).rgb, vec3(0.0));
        vec3 skyAntiSide = max(textureLod(skyScatLut, skyLutDirectionToUv(antiHemi), 0.0).rgb, vec3(0.0));
        vec3 hemiSide = mix(skyAntiSide, skySunSide, sunFaceMix);
        outSkyGi = skyZenith * 0.62 + hemiSide * 0.26 + skyAntiSide * 0.12;
        outAmbientBase = vec3(mix(0.004, 0.012, smoothstep(0.0, 0.25, lightDir.y)));
    }
    else
    {
        outSkyGi = vec3(0.18, 0.24, 0.34);
        outAmbientBase = vec3(0.008);
    }

    float hemiLift = mix(0.42, 1.0, clamp(N.y, 0.0, 1.0));
    float giScale = isOverworld ? 1.8 : 1.0;
    outBaseUnocc = outSkyGi * giScale * hemiLift + outAmbientBase;
}

vec3 lodNnSkyEnvProxy(vec3 lightDir, sampler2D skyScatLut, bool hasSkyScat)
{
    bool isNether = abs(cam.weatherParams.z - 2.0) < 0.25;
    bool isEnd = abs(cam.weatherParams.z - 3.0) < 0.25;
    if(isNether)
    {
        return vec3(0.24, 0.095, 0.06);
    }
    if(isEnd)
    {
        return vec3(0.035, 0.025, 0.055);
    }
    if(hasSkyScat)
    {
        vec3 horDir = normalize(vec3(lightDir.x, 0.22, lightDir.z));
        return max(textureLod(skyScatLut, skyLutDirectionToUv(horDir), 0.0).rgb, vec3(0.02));
    }
    return vec3(0.18, 0.24, 0.34);
}

void lodNnBuildFeatures(
    vec3 worldPos,
    vec3 N,
    vec3 lightDir,
    vec3 baseUnocc,
    out vec4 x0,
    out vec4 x1,
    out vec4 x2,
    out vec4 x3)
{
    vec3 sunDir0 = sunDirection();
    float baseLuma = dot(max(baseUnocc, vec3(0.0)), vec3(0.2126, 0.7152, 0.0722));
    x0 = vec4(N, dot(N, lightDir));
    x1 = vec4(lightDir, clamp((worldPos.y - 63.0) * (1.0 / 128.0), -1.5, 2.0));
    x2 = vec4(log(vec3(1.0) + max(baseUnocc, vec3(0.0))), log(1.0 + max(baseLuma, 0.0)) * 0.5);
    x3 = vec4(
        clamp(cam.weatherParams.x, 0.0, 1.0),
        clamp(cam.weatherParams.y, 0.0, 1.0),
        smoothstep(-0.05, 0.25, sunDir0.y),
        clamp(abs(N.y), 0.0, 1.0));
}

uint lodNnSpatialHashSlot(ivec3 c, uint salt)
{
    uint h = (uint(c.x) * 73856093u) ^ (uint(c.y) * 19349663u) ^ (uint(c.z) * 83492791u) ^ salt;
    h ^= h >> 16u;
    h *= 0x7feb352du;
    h ^= h >> 15u;
    return h & (LOD_NN_HASH_LEVEL_SLOTS - 1u);
}

vec2 lodNnHashSampleLevel(vec3 worldPos, float invCellSize, uint tableBase, uint salt)
{
    vec3 p = worldPos * invCellSize;
    ivec3 b = ivec3(floor(p));
    vec3 f = clamp(p - vec3(b), vec3(0.0), vec3(1.0));
    vec2 sum = vec2(0.0);
    for(int dz = 0; dz <= 1; ++dz)
    {
        float wz = (dz == 0) ? (1.0 - f.z) : f.z;
        for(int dy = 0; dy <= 1; ++dy)
        {
            float wyz = wz * ((dy == 0) ? (1.0 - f.y) : f.y);
            for(int dx = 0; dx <= 1; ++dx)
            {
                float w = wyz * ((dx == 0) ? (1.0 - f.x) : f.x);
                uint idx = tableBase + lodNnSpatialHashSlot(b + ivec3(dx, dy, dz), salt) * 2u;
                sum += vec2(nnWeights.w[idx], nnWeights.w[idx + 1u]) * w;
            }
        }
    }
    return sum;
}

vec4 lodNnBuildHashFeature(vec3 worldPos)
{
    vec2 f0 = lodNnHashSampleLevel(worldPos, 1.0 / 32.0, LOD_NN_HASH_L0_BASE, 0x13579bdfu);
    vec2 f1 = lodNnHashSampleLevel(worldPos, 1.0 / 8.0, LOD_NN_HASH_L1_BASE, 0x2468ace1u);
    return clamp(vec4(f0, f1), vec4(-1.5), vec4(1.5));
}

float lodNnDotW0(uint row, vec4 x0, vec4 x1, vec4 x2, vec4 x3, vec4 x4)
{
    uint b = row * 20u;
    float s = dot(vec4(LOD_NN_MLP_READ(b + 0u), LOD_NN_MLP_READ(b + 1u), LOD_NN_MLP_READ(b + 2u), LOD_NN_MLP_READ(b + 3u)), x0)
            + dot(vec4(LOD_NN_MLP_READ(b + 4u), LOD_NN_MLP_READ(b + 5u), LOD_NN_MLP_READ(b + 6u), LOD_NN_MLP_READ(b + 7u)), x1)
            + dot(vec4(LOD_NN_MLP_READ(b + 8u), LOD_NN_MLP_READ(b + 9u), LOD_NN_MLP_READ(b + 10u), LOD_NN_MLP_READ(b + 11u)), x2)
            + dot(vec4(LOD_NN_MLP_READ(b + 12u), LOD_NN_MLP_READ(b + 13u), LOD_NN_MLP_READ(b + 14u), LOD_NN_MLP_READ(b + 15u)), x3)
            + dot(vec4(LOD_NN_MLP_READ(b + 16u), LOD_NN_MLP_READ(b + 17u), LOD_NN_MLP_READ(b + 18u), LOD_NN_MLP_READ(b + 19u)), x4);
    return s + LOD_NN_MLP_READ(480u + row);
}

float lodNnDotW1(uint row, vec4 h0, vec4 h1, vec4 h2, vec4 h3, vec4 h4, vec4 h5)
{
    uint b = 504u + row * 24u;
    float s = dot(vec4(LOD_NN_MLP_READ(b + 0u), LOD_NN_MLP_READ(b + 1u), LOD_NN_MLP_READ(b + 2u), LOD_NN_MLP_READ(b + 3u)), h0)
            + dot(vec4(LOD_NN_MLP_READ(b + 4u), LOD_NN_MLP_READ(b + 5u), LOD_NN_MLP_READ(b + 6u), LOD_NN_MLP_READ(b + 7u)), h1)
            + dot(vec4(LOD_NN_MLP_READ(b + 8u), LOD_NN_MLP_READ(b + 9u), LOD_NN_MLP_READ(b + 10u), LOD_NN_MLP_READ(b + 11u)), h2)
            + dot(vec4(LOD_NN_MLP_READ(b + 12u), LOD_NN_MLP_READ(b + 13u), LOD_NN_MLP_READ(b + 14u), LOD_NN_MLP_READ(b + 15u)), h3)
            + dot(vec4(LOD_NN_MLP_READ(b + 16u), LOD_NN_MLP_READ(b + 17u), LOD_NN_MLP_READ(b + 18u), LOD_NN_MLP_READ(b + 19u)), h4)
            + dot(vec4(LOD_NN_MLP_READ(b + 20u), LOD_NN_MLP_READ(b + 21u), LOD_NN_MLP_READ(b + 22u), LOD_NN_MLP_READ(b + 23u)), h5);
    return s + LOD_NN_MLP_READ(1080u + row);
}

float lodNnDotW2(uint row, vec4 h0, vec4 h1, vec4 h2, vec4 h3, vec4 h4, vec4 h5)
{
    uint b = 1104u + row * 24u;
    float s = dot(vec4(LOD_NN_MLP_READ(b + 0u), LOD_NN_MLP_READ(b + 1u), LOD_NN_MLP_READ(b + 2u), LOD_NN_MLP_READ(b + 3u)), h0)
            + dot(vec4(LOD_NN_MLP_READ(b + 4u), LOD_NN_MLP_READ(b + 5u), LOD_NN_MLP_READ(b + 6u), LOD_NN_MLP_READ(b + 7u)), h1)
            + dot(vec4(LOD_NN_MLP_READ(b + 8u), LOD_NN_MLP_READ(b + 9u), LOD_NN_MLP_READ(b + 10u), LOD_NN_MLP_READ(b + 11u)), h2)
            + dot(vec4(LOD_NN_MLP_READ(b + 12u), LOD_NN_MLP_READ(b + 13u), LOD_NN_MLP_READ(b + 14u), LOD_NN_MLP_READ(b + 15u)), h3)
            + dot(vec4(LOD_NN_MLP_READ(b + 16u), LOD_NN_MLP_READ(b + 17u), LOD_NN_MLP_READ(b + 18u), LOD_NN_MLP_READ(b + 19u)), h4)
            + dot(vec4(LOD_NN_MLP_READ(b + 20u), LOD_NN_MLP_READ(b + 21u), LOD_NN_MLP_READ(b + 22u), LOD_NN_MLP_READ(b + 23u)), h5);
    return s + LOD_NN_MLP_READ(1296u + row);
}

vec4 lodNnSiLU(vec4 z)
{
    return z / (vec4(1.0) + exp(-clamp(z, vec4(-16.0), vec4(16.0))));
}

vec4 lodNnDSiLU(vec4 z)
{
    vec4 sig = vec4(1.0) / (vec4(1.0) + exp(-clamp(z, vec4(-16.0), vec4(16.0))));
    return sig * (vec4(1.0) + z * (vec4(1.0) - sig));
}

void lodNnForwardFull(
    vec4 x0, vec4 x1, vec4 x2, vec4 x3, vec4 x4,
    out vec4 z0_0, out vec4 z0_1, out vec4 z0_2, out vec4 z0_3, out vec4 z0_4, out vec4 z0_5,
    out vec4 h0_0, out vec4 h0_1, out vec4 h0_2, out vec4 h0_3, out vec4 h0_4, out vec4 h0_5,
    out vec4 z1_0, out vec4 z1_1, out vec4 z1_2, out vec4 z1_3, out vec4 z1_4, out vec4 z1_5,
    out vec4 h1_0, out vec4 h1_1, out vec4 h1_2, out vec4 h1_3, out vec4 h1_4, out vec4 h1_5,
    out vec4 yA, out vec4 yB,
    out vec4 t2A, out vec4 t2B)
{
    z0_0 = vec4(lodNnDotW0(0u, x0, x1, x2, x3, x4), lodNnDotW0(1u, x0, x1, x2, x3, x4), lodNnDotW0(2u, x0, x1, x2, x3, x4), lodNnDotW0(3u, x0, x1, x2, x3, x4));
    z0_1 = vec4(lodNnDotW0(4u, x0, x1, x2, x3, x4), lodNnDotW0(5u, x0, x1, x2, x3, x4), lodNnDotW0(6u, x0, x1, x2, x3, x4), lodNnDotW0(7u, x0, x1, x2, x3, x4));
    z0_2 = vec4(lodNnDotW0(8u, x0, x1, x2, x3, x4), lodNnDotW0(9u, x0, x1, x2, x3, x4), lodNnDotW0(10u, x0, x1, x2, x3, x4), lodNnDotW0(11u, x0, x1, x2, x3, x4));
    z0_3 = vec4(lodNnDotW0(12u, x0, x1, x2, x3, x4), lodNnDotW0(13u, x0, x1, x2, x3, x4), lodNnDotW0(14u, x0, x1, x2, x3, x4), lodNnDotW0(15u, x0, x1, x2, x3, x4));
    z0_4 = vec4(lodNnDotW0(16u, x0, x1, x2, x3, x4), lodNnDotW0(17u, x0, x1, x2, x3, x4), lodNnDotW0(18u, x0, x1, x2, x3, x4), lodNnDotW0(19u, x0, x1, x2, x3, x4));
    z0_5 = vec4(lodNnDotW0(20u, x0, x1, x2, x3, x4), lodNnDotW0(21u, x0, x1, x2, x3, x4), lodNnDotW0(22u, x0, x1, x2, x3, x4), lodNnDotW0(23u, x0, x1, x2, x3, x4));

    h0_0 = lodNnSiLU(z0_0);
    h0_1 = lodNnSiLU(z0_1);
    h0_2 = lodNnSiLU(z0_2);
    h0_3 = lodNnSiLU(z0_3);
    h0_4 = lodNnSiLU(z0_4);
    h0_5 = lodNnSiLU(z0_5);

    z1_0 = vec4(lodNnDotW1(0u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), lodNnDotW1(1u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), lodNnDotW1(2u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), lodNnDotW1(3u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5));
    z1_1 = vec4(lodNnDotW1(4u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), lodNnDotW1(5u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), lodNnDotW1(6u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), lodNnDotW1(7u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5));
    z1_2 = vec4(lodNnDotW1(8u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), lodNnDotW1(9u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), lodNnDotW1(10u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), lodNnDotW1(11u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5));
    z1_3 = vec4(lodNnDotW1(12u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), lodNnDotW1(13u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), lodNnDotW1(14u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), lodNnDotW1(15u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5));
    z1_4 = vec4(lodNnDotW1(16u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), lodNnDotW1(17u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), lodNnDotW1(18u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), lodNnDotW1(19u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5));
    z1_5 = vec4(lodNnDotW1(20u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), lodNnDotW1(21u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), lodNnDotW1(22u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), lodNnDotW1(23u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5));

    h1_0 = lodNnSiLU(z1_0) + h0_0;
    h1_1 = lodNnSiLU(z1_1) + h0_1;
    h1_2 = lodNnSiLU(z1_2) + h0_2;
    h1_3 = lodNnSiLU(z1_3) + h0_3;
    h1_4 = lodNnSiLU(z1_4) + h0_4;
    h1_5 = lodNnSiLU(z1_5) + h0_5;

    vec4 z2A = vec4(
        lodNnDotW2(0u, h1_0, h1_1, h1_2, h1_3, h1_4, h1_5),
        lodNnDotW2(1u, h1_0, h1_1, h1_2, h1_3, h1_4, h1_5),
        lodNnDotW2(2u, h1_0, h1_1, h1_2, h1_3, h1_4, h1_5),
        lodNnDotW2(3u, h1_0, h1_1, h1_2, h1_3, h1_4, h1_5));
    vec4 z2B = vec4(
        lodNnDotW2(4u, h1_0, h1_1, h1_2, h1_3, h1_4, h1_5),
        lodNnDotW2(5u, h1_0, h1_1, h1_2, h1_3, h1_4, h1_5),
        lodNnDotW2(6u, h1_0, h1_1, h1_2, h1_3, h1_4, h1_5),
        lodNnDotW2(7u, h1_0, h1_1, h1_2, h1_3, h1_4, h1_5));

    t2A.xyz = tanh(clamp(z2A.xyz * (1.0 / LOD_NN_OUT_SCALE), vec3(-6.0), vec3(6.0)));
    yA.xyz = LOD_NN_OUT_SCALE * t2A.xyz;
    yA.w = 1.0 / (1.0 + exp(-clamp(z2A.w, -12.0, 12.0)));
    t2A.w = yA.w;

    t2B.xyz = tanh(clamp(z2B.xyz * (1.0 / LOD_NN_OUT_SCALE), vec3(-6.0), vec3(6.0)));
    yB.xyz = LOD_NN_OUT_SCALE * t2B.xyz;
    yB.w = 1.0 / (1.0 + exp(-clamp(z2B.w, -12.0, 12.0)));
    t2B.w = yB.w;
}

void lodNnForwardEval(vec4 x0, vec4 x1, vec4 x2, vec4 x3, vec4 x4, out vec4 yA, out vec4 yB)
{
    vec4 z0_0, z0_1, z0_2, z0_3, z0_4, z0_5;
    vec4 h0_0, h0_1, h0_2, h0_3, h0_4, h0_5;
    vec4 z1_0, z1_1, z1_2, z1_3, z1_4, z1_5;
    vec4 h1_0, h1_1, h1_2, h1_3, h1_4, h1_5;
    vec4 t2A, t2B;
    lodNnForwardFull(
        x0, x1, x2, x3, x4,
        z0_0, z0_1, z0_2, z0_3, z0_4, z0_5,
        h0_0, h0_1, h0_2, h0_3, h0_4, h0_5,
        z1_0, z1_1, z1_2, z1_3, z1_4, z1_5,
        h1_0, h1_1, h1_2, h1_3, h1_4, h1_5,
        yA, yB, t2A, t2B);
}

#endif // LOD_NN_NEED_EVAL

#endif // LOD_NEURAL_COMMON_GLSL
