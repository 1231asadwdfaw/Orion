#version 460
// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#extension GL_EXT_ray_tracing : require
#extension GL_GOOGLE_include_directive : require

// 2026-10-20: 结构体单源化，见 hit_payload.glsl（六个 shader 共用同一份布局）。
#include "hit_payload.glsl"

layout(location = 0) rayPayloadInEXT HitPayload payload;

layout(binding = 2, set = 0) uniform CameraProperties {
    #include "camera_ubo.glsl"
} cam;

// 360-degree Octahedral Neural Cloud Reflection Sky-Dome for secondary rays (reflection / glass refraction).
// Baked by cloud_refl_dome.comp into binding 104 (zero 20-step march in .rmiss).
layout(binding = 104, set = 0) uniform sampler2D cloudReflDome;

// Physical sky scattering and sun transmittance are precomputed by
// sky_atmosphere.comp in an equirectangular projection before the RT pass.
layout(binding = 42, set = 0) uniform sampler2D skyScatteringTex;
layout(binding = 43, set = 0) uniform sampler2D skyTransmittanceTex;
#include "sky_hillaire_lut.glsl"

// Authored 2:1 equirectangular night sky (rt_star_map.png), replacing the
// procedural star field once the sun is down.  Miss-only, like the two sky
// textures above: stars must never leak into shadow, AO, GI or reflection rays.
layout(binding = 44, set = 0) uniform sampler2D starMap;

// Ice giant tracer/flow/ring atlas with NASA SVS star map in the upper left.
layout(binding = 60, set = 0) uniform sampler2D endSkyAtlas;


// Primary camera misses are tagged with this purpose by the raygen; the
// volumetric-cloud compute composite already covers those pixels.
const uint RT_PURPOSE_PRIMARY_SKY = 7u;

#ifndef RMISS_VISIBILITY_EARLYOUT
#define RMISS_VISIBILITY_EARLYOUT 1
#endif

// 2026-12-13 R8-7: rt_test_nocloud.rmiss.spv 仅服务于漫反射 GI (K2-I / SHaRC-Update)
// 与 K2-SunB，剔除星图/极光/日盘/月面/彩虹/冰晕/110 步末地光球 SDF，直读预烘焙天空 LUT
// + 1-tap DYNAMIC 云穹顶（131.9 KB -> <15 KB）。回退：-DRMISS_NOCLOUD_SLIM_R8=0。
#ifndef RMISS_NOCLOUD_SLIM_R8
#define RMISS_NOCLOUD_SLIM_R8 1
#endif

#ifndef ORION_CLOUD_GI_DOME_LOD
#define ORION_CLOUD_GI_DOME_LOD 3.0
#endif

// =====================================================
// 2026-10-22 MIS-A：GI 射线标记（bit 14）—— 与 rt_test.rgen 的
// RT_STATE_NO_SUN_DISK_BIT **必须同值**（rmiss 是独立 TU，宏/常量不跨文件）。
// 置位者是 rt_test.rgen 的 GI 回路 trace 点；置位时本 shader 不回传日盘，
// 因为太阳直射已由该顶点的 NEE 以 delta 近似估计，两份并存 = 重复计入 + 萤火虫。
// 只压日盘，日冕瓣（pow64，±8°）保留：它不是 delta，NEE 覆盖不到。
// =====================================================
#ifndef GI_SKIP_SUN_DISK
#define GI_SKIP_SUN_DISK 1
#endif
const uint RT_STATE_NO_SUN_DISK_BIT = 1u << 14u;

// =====================================================
// 2026-10-22 水面镜面反射的太阳遮挡（bit 15）—— 与 rt_test.rgen 的
// WATER_SKY_SUN_OCCLUSION / RT_STATE_NO_SUN_GLOW_BIT **必须同值**。
// 水面点在阴影里时，rgen 给反射射线同时置 bit 14（无日盘）与 bit 15（无日冕）。
// 日冕瓣 pow64 的半角约 ±8°，反射线可以从遮挡物边缘上方擦过去；它不带昼夜
// 开关之外的遮挡判定，所以必须在合成前压掉，否则阴影水面会出现太阳色白斑。
// 直射阳光下的反射不置位 ⇒ 镜面里的太阳逐位保留。
// A/B 回退：WATER_SKY_SUN_OCCLUSION=0（两处必须同值）。
// =====================================================
#ifndef WATER_SKY_SUN_OCCLUSION
#define WATER_SKY_SUN_OCCLUSION 1
#endif
const uint RT_STATE_NO_SUN_GLOW_BIT    = 1u << 15u;
const uint RT_STATE_GI_SKIP_CLOUDS_BIT = 1u << 19u;

#include "cloud_version.glsl"
#if ORION_CLOUD_V21
#include "sunset_v21.glsl"
#endif
#if defined(RMISS_SKIP_CLOUDS) && RMISS_NOCLOUD_SLIM_R8

#ifndef SKY_LUT_HORIZON_MAPPING
#define SKY_LUT_HORIZON_MAPPING 1
#endif

vec2 skyLutDirectionToUv(vec3 dir)
{
    const float TWO_PI = 6.28318530718;
    const float HALF_PI = 1.57079632679;
    float u = fract(atan(dir.z, dir.x) / TWO_PI);
    float elevation = asin(clamp(dir.y, -1.0, 1.0));
#if SKY_LUT_HORIZON_MAPPING
    float v = 0.5 + 0.5 * sign(elevation) *
        sqrt(clamp(abs(elevation) / HALF_PI, 0.0, 1.0));
#else
    float v = elevation / 3.14159265359 + 0.5;
#endif
    return vec2(u, v);
}

vec2 rmissDirToOctUv(vec3 n)
{
    n /= max(abs(n.x) + abs(n.y) + abs(n.z), 1.0e-6);
    if(n.z < 0.0)
    {
        vec2 s = vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
        n.xy = (1.0 - abs(n.yx)) * s;
    }
    return clamp(n.xy * 0.5 + 0.5, vec2(0.0), vec2(1.0));
}

void main()
{
    payload.hitDistance = -1.0;
    payload.normal = vec3(0.0);

#if RMISS_VISIBILITY_EARLYOUT
    {
        const uint missPurpose = payload.state & 0x7u;
        if(missPurpose == 5u || missPurpose == 3u || missPurpose == 2u)
        {
            payload.roughness = 1.0;
            payload.f0Metal = 0.0;
#ifndef ORION_RMISS_SLIM
            payload.emission = vec3(0.0);
#endif
            payload.parallaxRayTravel = 0.0;
            payload.pomSelfShadow = 1.0;
            return;
        }
    }
#endif

    const vec3 rayDir = gl_WorldRayDirectionEXT;
    const bool isEnd = abs(cam.weatherParams.z - 3.0) < 0.25;
    const vec4 scattering = textureLod(skyScatteringTex, skyLutDirectionToUv(rayDir), 0.0);
    vec3 finalColor = max(scattering.rgb, vec3(0.0));
#if ORION_CLOUD_V21
    float phase21 = fract(cam.historyParams.w) * 6.28318530718;
    vec3 sunDir = vec3(cos(phase21), SOLAR_LATITUDE_COS * sin(phase21), SOLAR_LATITUDE_SIN * sin(phase21));
    finalColor = sunsetV21(finalColor, rayDir, sunDir, cam.weatherParams.xyz, cam.skyModelParams.x, false);
#if ORION_CLOUD_V23B
    finalColor = sunrise23(finalColor, rayDir, sunDir, cam.weatherParams.xyz, cam.skyModelParams.x, false);
#endif
#endif

#if WATER_SKY_SUN_OCCLUSION
    if((payload.state & RT_STATE_NO_SUN_GLOW_BIT) != 0u && !isEnd)
    {
        finalColor *= 1.0 - clamp(scattering.a, 0.0, 1.0);
    }
#endif

    // rt_test_nocloud.rmiss (GI / SHaRC): in Dynamic mode, capture clouds into SkyLight GI via 1-tap dome
    if((payload.state & 0x7u) != RT_PURPOSE_PRIMARY_SKY &&
       cam.skyModelParams.x > 0.5 &&
       abs(cam.weatherParams.z - 1.0) < 0.25 &&
       cam.cloudParams1.w >= 0.5 &&
       rayDir.y > -0.02)
    {
        vec4 dome = textureLod(cloudReflDome, rmissDirToOctUv(rayDir), ORION_CLOUD_GI_DOME_LOD);
        dome.rgb = clamp(mix(dome.rgb, vec3(0.0), bvec3(isnan(dome.rgb.x), isnan(dome.rgb.y), isnan(dome.rgb.z))), vec3(0.0), vec3(64.0));
        dome.a = clamp(dome.a, 0.0, 1.0);
#if ORION_CLOUD_V21
        dome.rgb = sunsetV21(dome.rgb, rayDir, sunDir, cam.weatherParams.xyz, cam.skyModelParams.x, true);
#if ORION_CLOUD_V23B
        dome.rgb = sunrise23(dome.rgb, rayDir, sunDir, cam.weatherParams.xyz, cam.skyModelParams.x, true);
#endif
#endif
        finalColor = finalColor * dome.a + dome.rgb;
    }

    if((payload.state & 0x7u) != 5u)
    {
        payload.albedoPacked = packSkyRadianceUnorm(finalColor);
    }
    payload.roughness = 1.0;
    payload.f0Metal = 0.0;
#ifndef ORION_RMISS_SLIM
    payload.emission = vec3(0.0);
#endif
    payload.parallaxRayTravel = 0.0;
    payload.pomSelfShadow = 1.0;
}

#elif defined(RMISS_REFL_SLIM)

// 2026-12-31 Batch 10: 100% lossless slim secondary reflection/glass miss (~30 KB vs 315.5 KB).
// Preserves exact physical sky LUT, sunset/sunrise, 1-tap cloudReflDome parallax clouds,
// solar disk with limb darkening & atmospheric transmittance, and WATER_SKY_SUN_OCCLUSION;
// strips primary-sky-only bloat (starMap, aurora, rainbow, 22deg ice halos, cirrus, NLC, 110-step End orb).
#ifndef SKY_LUT_HORIZON_MAPPING
#define SKY_LUT_HORIZON_MAPPING 1
#endif

vec2 skyLutDirectionToUv(vec3 dir)
{
    const float TWO_PI = 6.28318530718;
    const float HALF_PI = 1.57079632679;
    float u = fract(atan(dir.z, dir.x) / TWO_PI);
    float elevation = asin(clamp(dir.y, -1.0, 1.0));
#if SKY_LUT_HORIZON_MAPPING
    float v = 0.5 + 0.5 * sign(elevation) *
        sqrt(clamp(abs(elevation) / HALF_PI, 0.0, 1.0));
#else
    float v = elevation / 3.14159265359 + 0.5;
#endif
    return vec2(u, v);
}

vec2 rmissDirToOctUv(vec3 n)
{
    n /= max(abs(n.x) + abs(n.y) + abs(n.z), 1.0e-6);
    if(n.z < 0.0)
    {
        vec2 s = vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
        n.xy = (1.0 - abs(n.yx)) * s;
    }
    return clamp(n.xy * 0.5 + 0.5, vec2(0.0), vec2(1.0));
}

float rmissSlimIntersectShell(float originR, float rayDirY, float sphereR)
{
    float b = originR * rayDirY;
    float c0 = originR * originR - sphereR * sphereR;
    float d = b * b - c0;
    if(d < 0.0) return -1.0;
    float s = sqrt(d);
    float q = -(b + (b >= 0.0 ? s : -s));
    if(abs(q) < 1.0e-9) return 0.0;
    return c0 / q;
}

float rmissSlimSolarCubic(float x)
{
    float t = max(1.0 - x, 0.0);
    return t * t * t;
}

void main()
{
    payload.hitDistance = -1.0;
    payload.normal = vec3(0.0);

#if RMISS_VISIBILITY_EARLYOUT
    {
        const uint missPurpose = payload.state & 0x7u;
        if(missPurpose == 5u || missPurpose == 3u || missPurpose == 2u)
        {
            payload.roughness = 1.0;
            payload.f0Metal = 0.0;
#ifndef ORION_RMISS_SLIM
            payload.emission = vec3(0.0);
#endif
            payload.parallaxRayTravel = 0.0;
            payload.pomSelfShadow = 1.0;
            return;
        }
    }
#endif

    const vec3 rayDir = gl_WorldRayDirectionEXT;
    const bool isEnd = abs(cam.weatherParams.z - 3.0) < 0.25;
    const float dayAngle = fract(cam.historyParams.w) * 6.28318530718;
    const vec3 sunDir = normalize(vec3(
        cos(dayAngle),
        SOLAR_LATITUDE_COS * sin(dayAngle),
        SOLAR_LATITUDE_SIN * sin(dayAngle)));

    const vec4 scattering = textureLod(skyScatteringTex, skyLutDirectionToUv(rayDir), 0.0);
    vec3 finalColor = max(scattering.rgb, vec3(0.0));
#if ORION_CLOUD_V21
    finalColor = sunsetV21(finalColor, rayDir, sunDir, cam.weatherParams.xyz, cam.skyModelParams.x, false);
#if ORION_CLOUD_V23B
    finalColor = sunrise23(finalColor, rayDir, sunDir, cam.weatherParams.xyz, cam.skyModelParams.x, false);
#endif
#endif

#if WATER_SKY_SUN_OCCLUSION
    if((payload.state & RT_STATE_NO_SUN_GLOW_BIT) != 0u && !isEnd)
    {
        finalColor *= 1.0 - clamp(scattering.a, 0.0, 1.0);
    }
#endif

    // Secondary solar disk (exact match to evaluateSolarDisk with cameraRay=false)
    if(!isEnd && (payload.state & RT_STATE_NO_SUN_DISK_BIT) == 0u &&
       dot(rayDir, sunDir) > 0.997 && cam.skyParams0.x > 0.0)
    {
        const SkyAtmoParams atmo = skyAtmoFromUbo(cam.atmoParams0, cam.atmoParams1, cam.atmoParams2);
        const float camAltKm = max(cam.playerPositionAndWater.y, 0.0) * 0.001;
        const float rCamKm = SKY_HIL_BOTTOM_KM + camAltKm + 0.001;
        const float horizon = skyHilHorizonMu(rCamKm);
        const float radius = radians(0.5 * clamp(cam.skyParams0.z, 0.10, 2.0));
        const float low = 1.0 - smoothstep(0.0, 0.22, sunDir.y);
        const float verticalScale = 1.0 - 0.14 * low;
        const vec3 delta = rayDir - sunDir;
        const float d2 = dot(delta, delta);
        const float vertical = delta.y / verticalScale;
        const float r = sqrt(max(0.0, d2 + vertical * vertical - delta.y * delta.y)) / radius;
        const float coverage = 1.0 - smoothstep(1.0 - 0.095, 1.0 + 0.095, r);
        const float mu = sqrt(max(0.0, 1.0 - r * r));
        const float q = 1.0 - mu;
        const vec3 limb = vec3(1.0) - q * (vec3(0.35, 0.40, 0.50) + q * vec3(0.48, 0.50, 0.53));
        const vec3 profile = mix(max(limb, vec3(0.0)), vec3(rmissSlimSolarCubic(r)), 0.38);
        const float aa = 0.015 * radius;
        const float visible = smoothstep(horizon - aa, horizon + aa, rayDir.y);
        const vec3 trans = skyHilTransmittanceToTop(skyTransmittanceTex, rCamKm, max(horizon, rayDir.y));
        vec3 tint = vec3(1.0, 0.98, 0.94);
        if(cam.skyModelParams.x > 0.5)
        {
            tint *= mix(vec3(1.18, 0.62, 0.30), vec3(1.04, 0.96, 0.84), smoothstep(0.0, 0.25, rayDir.y));
        }
        const float weatherAltFade = 1.0 - smoothstep(4.0, 12.0, camAltKm);
        const float rainCelestial = mix(1.0, 0.05, clamp(cam.weatherParams.x, 0.0, 1.0) * weatherAltFade);
        const float diskScale = max(cam.skyParams0.x, 0.0) * atmo.sunIrradianceTOA * 8.5;
        finalColor += (coverage * profile) * tint * trans * (visible * diskScale * rainCelestial);
    }

    // 1-tap cloudReflDome (exact match to sampleVolumetricClouds & Dynamic GI dome fallback)
    if((payload.state & 0x7u) != RT_PURPOSE_PRIMARY_SKY &&
       abs(cam.weatherParams.z - 1.0) < 0.25 &&
       cam.cloudParams1.w >= 0.5)
    {
        if((payload.state & RT_STATE_GI_SKIP_CLOUDS_BIT) == 0u)
        {
            const float PLANET_R = 6360000.0;
            const float botH = max(cam.cloudParams0.x, 96.0);
            const float thk = max(cam.cloudParams0.y, 256.0);
            const float midR = PLANET_R + botH + 0.35 * thk;
            const vec3 camPosWorld = cam.viewInverse[3].xyz;
            const vec3 originP = gl_WorldRayOriginEXT + vec3(0.0, PLANET_R, 0.0);
            const float tMid = rmissSlimIntersectShell(length(originP), rayDir.y, midR);
            vec3 sampleDir = rayDir;
            if(tMid > 50.0)
            {
                const float tClamped = clamp(tMid, 350.0, 32000.0);
                const vec3 rel = (gl_WorldRayOriginEXT + rayDir * tClamped) - camPosWorld;
                if(dot(rel, rel) > 1.0)
                {
                    sampleDir = normalize(rel);
                }
            }
            vec4 dome = textureLod(cloudReflDome, rmissDirToOctUv(sampleDir), 0.0);
            dome.rgb = clamp(mix(dome.rgb, vec3(0.0), bvec3(isnan(dome.rgb.x), isnan(dome.rgb.y), isnan(dome.rgb.z))), vec3(0.0), vec3(64.0));
            dome.a = clamp(dome.a, 0.0, 1.0);
#if ORION_CLOUD_V21
            dome.rgb = sunsetV21(dome.rgb, rayDir, sunDir, cam.weatherParams.xyz, cam.skyModelParams.x, true);
#if ORION_CLOUD_V23B
            dome.rgb = sunrise23(dome.rgb, rayDir, sunDir, cam.weatherParams.xyz, cam.skyModelParams.x, true);
#endif
#endif
            finalColor = finalColor * dome.a + dome.rgb;
        }
        else if(cam.skyModelParams.x > 0.5 && rayDir.y > -0.02)
        {
            vec4 dome = textureLod(cloudReflDome, rmissDirToOctUv(rayDir), ORION_CLOUD_GI_DOME_LOD);
            dome.rgb = clamp(mix(dome.rgb, vec3(0.0), bvec3(isnan(dome.rgb.x), isnan(dome.rgb.y), isnan(dome.rgb.z))), vec3(0.0), vec3(64.0));
            dome.a = clamp(dome.a, 0.0, 1.0);
#if ORION_CLOUD_V21
            dome.rgb = sunsetV21(dome.rgb, rayDir, sunDir, cam.weatherParams.xyz, cam.skyModelParams.x, true);
#if ORION_CLOUD_V23B
            dome.rgb = sunrise23(dome.rgb, rayDir, sunDir, cam.weatherParams.xyz, cam.skyModelParams.x, true);
#endif
#endif
            finalColor = finalColor * dome.a + dome.rgb;
        }
    }

    if((payload.state & 0x7u) != 5u)
    {
        payload.albedoPacked = packSkyRadianceUnorm(finalColor);
    }
    payload.roughness = 1.0;
    payload.f0Metal = 0.0;
#ifndef ORION_RMISS_SLIM
    payload.emission = vec3(0.0);
#endif
    payload.parallaxRayTravel = 0.0;
    payload.pomSelfShadow = 1.0;
}

#else // !(defined(RMISS_SKIP_CLOUDS) && RMISS_NOCLOUD_SLIM_R8) && !defined(RMISS_REFL_SLIM)

// 3D 分形噪声（orbWisps / orbPlasma 使用）
float hash3D(vec3 p) {
    p = fract(p * vec3(123.34, 456.21, 789.12));
    p += dot(p, p + 34.45);
    return fract(p.x * p.y * p.z);
}

float noise3D(vec3 p) {
    vec3 i = floor(p);
    vec3 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    float n = dot(i, vec3(1.0, 57.0, 113.0));
    return mix(
        mix(mix(hash3D(i + vec3(0,0,0)), hash3D(i + vec3(1,0,0)), f.x),
            mix(hash3D(i + vec3(0,1,0)), hash3D(i + vec3(1,1,0)), f.x), f.y),
        mix(mix(hash3D(i + vec3(0,0,1)), hash3D(i + vec3(1,0,1)), f.x),
            mix(hash3D(i + vec3(0,1,1)), hash3D(i + vec3(1,1,1)), f.x), f.y), f.z);
}

// Selected equinox path, identical to the primary raygen.
// 0.0 = due-east sunrise, 0.25 = local noon, 0.5 = due-west sunset.

// 星图采样（directionToEquirect / starSphereSampleDirectionRate / evaluateStarMap*）。
// 2026-10-06 抽成共享头：sky_atmosphere.comp 也要把星图算进天空 LUT，
// 两处必须逐位一致。自定义 sampler `starMap` 已在上面 declared（binding 44）。
#include "star_map_common.glsl"

// 2026-10-07 末地光源球开关（定义见下方 include 的 sky_model_common.glsl，
// 本函数在其之前，提前兜底；重复定义同值合法）。
#ifndef END_ORB_ENABLE
#define END_ORB_ENABLE 1
#endif

vec3 getTimeDrivenSunDirection()
{
    const float TWO_PI = 6.28318530718;
    float dayAngle =
        fract(cam.historyParams.w) * TWO_PI;

#if END_ORB_ENABLE
    if(abs(cam.weatherParams.z - 3.0) < 0.25) return cam.endSun.xyz;
#endif

    return vec3(
        cos(dayAngle),
        SOLAR_LATITUDE_COS * sin(dayAngle),
        SOLAR_LATITUDE_SIN * sin(dayAngle)
    );
}

float getTimeDrivenSunElevation()
{
    const float TWO_PI = 6.28318530718;
#if END_ORB_ENABLE
    // Select solar lighting even below the island. No lunar fallback in vacuum.
    if(abs(cam.weatherParams.z - 3.0) < 0.25) return 1.0;
#endif
    return SOLAR_LATITUDE_COS *
        sin(fract(cam.historyParams.w) * TWO_PI);
}

// =============================================================================
// 2026-11-16 月亮方向（与 rgen 的 getTimeDrivenMoonDirection 逐字同式，
// 也与 sky_model_common.glsl 的 moonEclipticDirectionAt / moonDecalPhase01 同式；
// 本文件在那个头 include 之前就要用，只能内联 —— **改一处必须改三处**）。
//
// 旧实现把太阳方向取反当月亮（月亮永远在太阳正对面、永远满月）。现实里月亮
// 按**月相**沿同一条日轨移动：
//   月相 0   ⇒ 偏移 +0.5 圈 ⇒ 与太阳正对（满月）—— 与旧 -sunDirection 等价
//   月相 0.5 ⇒ 偏移 +0.0 圈 ⇒ 与太阳重合（新月）
// 于是月亮会出现在白天的天上（上弦/下弦），太阳与月亮不再互斥。
// =============================================================================
float getTimeDrivenMoonElevation()
{
    const float TWO_PI = 6.28318530718;
#if END_ORB_ENABLE
    if(abs(cam.weatherParams.z - 3.0) < 0.25)
    {
        return 1.0;
    }
#endif
    float moonAngle = fract(
        fract(cam.historyParams.w) + cam.sssParams.z + 0.5) * TWO_PI;
    return SOLAR_LATITUDE_COS * sin(moonAngle);
}

vec3 getTimeDrivenMoonDirection()
{
    const float TWO_PI = 6.28318530718;
#if END_ORB_ENABLE
    if(abs(cam.weatherParams.z - 3.0) < 0.25)
    {
        return vec3(0.0, 1.0, 0.0);
    }
#endif
    float moonAngle = fract(
        fract(cam.historyParams.w) + cam.sssParams.z + 0.5) * TWO_PI;
    return vec3(cos(moonAngle), SOLAR_LATITUDE_COS * sin(moonAngle),
        SOLAR_LATITUDE_SIN * sin(moonAngle));
}


#include "sky_model_common.glsl"

// 2026-10-09 末地天空（图集银河 UV + 程序化银河）的单一真源。必须在
// sky_model_common.glsl 之后（要 END_SPACE_STRENGTH / END_SKY_SPIN_RATE）；
// 自定义 sampler `endSkyAtlas` 已在上面声明（binding 60）。
#include "end_sky_common.glsl"

// 拂晓时星场保留的比例（1.0 = 不减弱）。拂晓天幕已在发光，星要压下去。
const float PREDAWN_STAR_FADE = 0.65;

#include "sky_sun_common.glsl"
// 2026-10-06 极光（雪地 / 云杉群系）。必须在相机块之后 —— 它读 cam.auroraParams
// （CameraUBO 尾部新增字段），而其它消费者没有声明那一格，所以是独立头文件。
#include "aurora_common.glsl"
#include "sky_cirrus_sheet.glsl"
#ifndef RMISS_SKIP_CLOUDS
#include "sky_nlc.glsl"
#endif


vec2 rmissDirToOctUv(vec3 n)
{
    n /= max(abs(n.x) + abs(n.y) + abs(n.z), 1.0e-6);
    if(n.z < 0.0)
    {
        vec2 s = vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
        n.xy = (1.0 - abs(n.yx)) * s;
    }
    return clamp(n.xy * 0.5 + 0.5, vec2(0.0), vec2(1.0));
}

#ifndef RMISS_SKIP_CLOUDS

float rmissIntersectShell(float originR, float rayDirY, float sphereR)
{
    float b = originR * rayDirY;
    float c0 = originR * originR - sphereR * sphereR;
    float d = b * b - c0;
    if(d < 0.0) return -1.0;
    float s = sqrt(d);
    float q = -(b + (b >= 0.0 ? s : -s));
    if(abs(q) < 1.0e-9) return 0.0;
    return c0 / q;
}

vec4 sampleVolumetricClouds(vec3 rayOrigin, vec3 rayDir, vec3 activeLightDir) {
    if(abs(cam.weatherParams.z - 1.0) >= 0.25 || cam.cloudParams1.w < 0.5)
    {
        return vec4(0.0, 0.0, 0.0, 1.0);
    }

    const float PLANET_R = 6360000.0;
    const float botH = max(cam.cloudParams0.x, 96.0);
    const float thk = max(cam.cloudParams0.y, 256.0);
    const float midR = PLANET_R + botH + 0.35 * thk;
    const vec3 camPosWorld = cam.viewInverse[3].xyz;
    const vec3 originP = rayOrigin + vec3(0.0, PLANET_R, 0.0);
    const float tMid = rmissIntersectShell(length(originP), rayDir.y, midR);

    vec3 sampleDir = rayDir;
    if(tMid > 50.0)
    {
        float tClamped = clamp(tMid, 350.0, 32000.0);
        vec3 hitWorld = rayOrigin + rayDir * tClamped;
        vec3 rel = hitWorld - camPosWorld;
        if(dot(rel, rel) > 1.0)
        {
            sampleDir = normalize(rel);
        }
    }

    vec4 dome = textureLod(cloudReflDome, rmissDirToOctUv(sampleDir), 0.0);
    dome.rgb = mix(dome.rgb, vec3(0.0), bvec3(isnan(dome.rgb.x), isnan(dome.rgb.y), isnan(dome.rgb.z)));
    dome.rgb = min(max(dome.rgb, vec3(0.0)), vec3(64.0));
    dome.a = clamp(dome.a, 0.0, 1.0);
    return dome;
}
#endif

// directionToEquirect 见 star_map_common.glsl（与 sky_atmosphere.comp 的
// directionForPixel 严格互逆，是天空 LUT / 星图的共享映射）。

// 程序化哈希星空：
// 按世界方向划分网格单元，每个单元至多一颗星，亮度/位置/闪烁由哈希决定。
float hash13(vec3 p)
{
    p = fract(p * 0.1031);
    p += dot(p, p.zyx + 31.32);
    return fract((p.x + p.y) * p.z);
}



// 星空日周自转 / 星图采样已抽到 star_map_common.glsl（与 sky_atmosphere.comp
// 的天空 LUT 共用同一份实现，见该文件头部说明）。

float starFieldLayer(vec3 dir, float cellScale, float densityThreshold, float sizeBase, float sizeRange)
{
    // ⚠ 这条程序化星场只在 STAR_MAP_ENABLED=false 时启用（默认 true ⇒ 死代码），
    //   所以固定 rate 1.0，不跟随末地的 END_SKY_SPIN_RATE。
    dir = starSphereSampleDirection(dir);

    vec3 p = dir * cellScale;
    vec3 cell = floor(p);
    vec3 f = fract(p) - 0.5;

    float h = hash13(cell);
    if(h < densityThreshold)
    {
        return 0.0;
    }

    vec3 starPosition = vec3(
        hash13(cell + vec3(19.19, 13.13, 7.77)),
        hash13(cell + vec3(31.27, 27.27, 23.23)),
        hash13(cell + vec3(3.5, 5.5, 9.9))
    ) - 0.5;

    float distanceToStar = length(f - starPosition);
    float size = sizeBase + sizeRange * fract(h * 91.7);
    float brightness = smoothstep(size, size * 0.3, distanceToStar);
    brightness *= brightness;

    // 轻微闪烁，相位与单元哈希绑定，保证帧间稳定
    float twinkle = 0.75 + 0.25 * sin(float(cam.frameCount) * 0.03 + h * 41.0);
    return brightness * twinkle;
}

float evaluateStarField(vec3 dir)
{
    // 亮星层：稀疏、较大；暗星层：密集、较小
    float bright = starFieldLayer(dir, 90.0, 0.97, 0.040, 0.030);
    float dim = starFieldLayer(dir, 45.0, 0.88, 0.016, 0.020);
    // 星空强度滑杆由调用方统一施加，两条星场分支才等价。
    return bright * 1.4 + dim * 0.35;
}

// 星图解码（STAR_MAP_* 常量与 evaluateStarMap*）同样在 star_map_common.glsl。

// 分析式太阳透射染色（物理天空关闭时的兜底）：
// 空气质量的 Rayleigh 逐通道消光，日落时红化。
vec3 analyticSunTint(float elevationSin)
{
    float airmass = 1.0 / max(elevationSin, 0.03);
    return exp(-vec3(0.020, 0.065, 0.185) * airmass);
}

// Visible solar disk. DYNAMIC Sun_Disk uses a radial power (SunSoftness=3
// in the BP defaults). Keep a photosphere under that gradient so the
// angular diameter UI still describes the limb. The cloud composite
// already attenuates direct sunlight, including its ballistic component.
float solarCubic(float x)
{
    float t = max(1.0-x,0.0);
    return t*t*t;
}

vec3 evaluateSolarDisk(vec3 ray, vec3 sun, float rCamKm, float pixel,
                       float mieRatio, bool cameraRay)
{
    float radius = radians(0.5*clamp(cam.skyParams0.z,0.10,2.0));
    float horizon = skyHilHorizonMu(rCamKm);
    float low = 1.0-smoothstep(0.0,0.22,sun.y);
    float verticalScale = 1.0-0.14*low;
    // Chord distance retains precision at the 0.10 degree minimum.
    vec3 delta = ray-sun;
    float d2 = dot(delta,delta);
    float vertical = delta.y/verticalScale;
    float r = sqrt(max(0.0,d2 + vertical*vertical - delta.y*delta.y))/radius;
    float footprint = cameraRay ? pixel : 0.0;
    float edge = clamp(0.55*footprint/radius,0.095,1.0);
    float coverage = 1.0-smoothstep(1.0-edge,1.0+edge,r);
    float mu = sqrt(max(0.0,1.0-r*r));
    float q = 1.0-mu;
    vec3 limb = vec3(1.0)-q*(vec3(0.35,0.40,0.50)+q*vec3(0.48,0.50,0.53));
    vec3 profile = mix(max(limb,vec3(0.0)),vec3(solarCubic(r)),0.38);
    vec3 radiance = coverage*profile;

#ifndef ORION_MOON_LOOK_V2
#define ORION_MOON_LOOK_V2 1
#endif
#ifndef ORION_HIGH_ALT_FIX
#define ORION_HIGH_ALT_FIX 1
#endif

    // DYNAMIC Sun_Centered_Gradient flattens near the horizon. Only fill
    // the narrow gap between limb and atmospheric Mie scattering.
    // Keep additional glare out of GI, water and glass reflection rays.
    if(cameraRay)
    {
        float shine = solarCubic(r/3.0);
        float stretch = 1.0 + 2.0*(1.0-clamp(sun.y,0.0,1.0));
        float wide2 = d2 + (stretch*stretch-1.0)*delta.y*delta.y;
        float wide = solarCubic(wide2/(0.075*0.075));
#if ORION_HIGH_ALT_FIX
        float camAltKmSol = max(rCamKm - SKY_HIL_BOTTOM_KM, 0.0);
        wide *= exp(-camAltKmSol / 12.0);
#endif
        float above = smoothstep(horizon-radius,horizon+radius,sun.y);
        float weight = (1.0-0.75*mieRatio)*above;
#if ORION_CLOUD_V23B
        weight *= 1.-.62*morning23(sun,cam.weatherParams.xyz,cam.skyModelParams.x);
#endif
        radiance += vec3(1.0,0.965,0.90)*weight*(0.045*shine+0.0035*wide);
    }

    // Sample the optical path of each visible part of the disk. The
    // planet clips the lower edge first, even when the center has set.
    float aa = max(0.55*footprint,0.015*radius);
    float visible = smoothstep(horizon-aa,horizon+aa,ray.y);
    vec3 trans = skyHilTransmittanceToTop(skyTransmittanceTex,rCamKm,max(horizon,ray.y));
    vec3 tint = vec3(1.0,0.98,0.94);
    if(cam.skyModelParams.x > 0.5)
        tint *= mix(vec3(1.18,0.62,0.30),vec3(1.04,0.96,0.84),smoothstep(0.0,0.25,ray.y));
    return radiance*tint*trans*visible;
}

// ---------------------------------------------------------------- moon ----
// NASA SVS CGI Moon Kit, baked into starMap alpha by tools/BakeLunarAtlas.java.
// 2026-11-16：白天月亮（上弦/下弦常有）的对比度压缩。真实白天月面亮度相对
// 天空只高一点点，直接按 MOON_DISK_LUMINANCE 画会硬成一块贴纸。
// 1.0 = 不压（回到"只有夜里才看得见月亮"的观感）。
// 这个宏只是**编译期默认值**；实际值由 UI 车道 cam.moonParams.y 下发。
#ifndef MOON_DAYLIGHT_DIM
#define MOON_DAYLIGHT_DIM 0.85
#endif

// 2026-11-16 白天月亮亮度的 UI 车道。z 是有效性标记：旧 DLL 不写这块（全 0）
// ⇒ 回落到编译期默认值，避免"只换 shader 不换 DLL"时白天月亮整片消失。
// ⚠ 必须在文件作用域定义（main() 内只能放 #define，不能放函数）。
float moonDaylightDimUi()
{
    return cam.moonParams.z > 0.5
        ? clamp(cam.moonParams.y, 0.0, 1.0)
        : MOON_DAYLIGHT_DIM;
}

vec2 lunarTile(vec2 uv, float level)
{
    float n = 512.0 * exp2(-level);
    vec2 p = vec2(0.0, 1024.0 - 2.0*n) + clamp(uv*n, vec2(0.5), vec2(n-0.5));
    vec2 scale = 1.0 / vec2(4096.0, 2048.0);
    return vec2(textureLod(starMap, p*scale, 0.0).a,
                textureLod(starMap, (p+vec2(512,0))*scale, 0.0).a);
}

// Orbit pole fixes lunar north, including at moonrise and moonset.
// Local +Z points OUT of the visible hemisphere, back toward the camera.
float evaluateMoonCoverage(vec3 ray, vec3 moon, float radius, float pixel)
{
    vec3 north = vec3(0.0, SOLAR_LATITUDE_SIN, -SOLAR_LATITUDE_COS);
    vec3 east = cross(moon, north);
    vec2 xy = vec2(dot(ray, east), dot(ray, north)) / radius;
    float r = length(xy);
#if ORION_MOON_LOOK_V2
    float aa = clamp(max(0.85 * pixel / radius, 0.0035), 0.0035, 0.25);
#else
    float aa = clamp(0.60 * pixel / radius, 0.001, 0.25);
#endif
    return 1.0 - smoothstep(1.0 - aa, 1.0 + aa, r);
}

vec3 evaluateMoonSurface(vec3 ray, vec3 moon, vec3 sun, float radius, float pixel)
{
    vec3 north = vec3(0, SOLAR_LATITUDE_SIN, -SOLAR_LATITUDE_COS);
    vec3 east = cross(moon, north);
    vec2 xy = vec2(dot(ray,east),dot(ray,north))/radius;
    float r = length(xy);
#if ORION_MOON_LOOK_V2
    float aa = clamp(max(0.85*pixel/radius, 0.0035), 0.0035, 0.25);
#else
    float aa = clamp(0.60*pixel/radius, 0.001, 0.25);
#endif
    float coverage = 1.0-smoothstep(1.0-aa,1.0+aa,r);
    if(coverage <= 0.0) return vec3(0);
    xy /= max(r,1.0);
    float z = sqrt(max(0.0,1.0-dot(xy,xy)));
    vec2 uv = 0.5 + xy*vec2(0.5,-0.5);
    float lod = clamp(log2(192.0*pixel/radius),0.0,5.0);
    vec2 terrain = mix(lunarTile(uv,floor(lod)),lunarTile(uv,ceil(lod)),fract(lod));
#if ORION_MOON_LOOK_V2
    float albedo = pow(terrain.x, 2.30) * 1.80;
    // Subtle authentic lunar mineral tint: cooler basaltic maria vs warm ivory highlands.
    vec3 mineralTint = mix(vec3(0.86, 0.90, 0.98), vec3(1.04, 1.01, 0.96),
                           smoothstep(0.30, 0.72, terrain.x));
    float slope = (terrain.y * 255.0 - 128.0) / 508.0;
    vec2 light = vec2(dot(sun, east), -dot(sun, moon));
    float mu = dot(vec2(xy.x, z), light);
    float relief = dot(vec2(z, -xy.x), light) / max(length(vec2(xy.x, z)), 0.1);
    // Keep gentle crater micro-relief alive near full moon (real lunar 5.1 deg inclination + cavity).
    float reliefWeight = max(1.0 - abs(light.y), 0.24);
    float incidence = mu + slope * relief * reliefWeight;
    float lit = max(incidence, 0.0);
    // Balanced Lommel-Seeliger + Lambert + soft spherical limb roll-off so the moon reads
    // as a 3D sunlit sphere rather than a bright-rimmed 2D cutout sticker.
    float ls = 2.0 * lit / max(lit + z, 0.001);
    float scatter = mix(ls, lit, 0.30);
    float sphericalLimb = mix(0.62, 1.0, pow(z, 0.45));
    float craterCavity = 1.0 - 0.14 * min(abs(slope) * 2.5, 1.0);
    scatter *= sphericalLimb * craterCavity * smoothstep(-aa, aa, incidence) * (0.64 + 0.36 * max(light.y, 0.0));
    float earth = 0.016 * (1.0 - light.y) * 0.5 * (1.0 - smoothstep(-0.15, 0.02, sun.y));
    return coverage * albedo * mineralTint * (vec3(scatter) + earth * vec3(0.64, 0.78, 1.0));
#else
    float albedo = pow(terrain.x,2.2)*1.65;
    float slope = (terrain.y*255.0-128.0)/508.0;
    vec2 light = vec2(dot(sun,east),-dot(sun,moon));
    float mu = dot(vec2(xy.x,z),light);
    float relief = dot(vec2(z,-xy.x),light)/max(length(vec2(xy.x,z)),0.1);
    float incidence = mu + slope*relief*(1.0-abs(light.y));
    // Lommel-Seeliger with a small diffuse term. Fade the lunar night side
    // into twilight through earthshine, independent of the terrain light floor.
    float lit = max(incidence,0.0);
    float scatter = mix(2.0*lit/max(lit+z,0.001),lit,0.18);
    scatter *= smoothstep(-aa,aa,incidence) * (0.60+0.40*max(light.y,0.0));
    float earth = 0.014*(1.0-light.y)*0.5*(1.0-smoothstep(-0.15,0.02,sun.y));
    return coverage*albedo*(vec3(scatter)+earth*vec3(0.64,0.78,1.0));
#endif
}

// =============================================================================
// 2026-11-16 22° 冰晕 / 幻日 / 月晕 / 月华
//
// 真实成因：高空卷层云的六角冰晶把阳光折射 22°（月晕同理折射月光），
// 形成 22° 的色散环；太阳两侧同仰角、方位差 ±22° 处是幻日。
// 这是雪原/高原最有辨识度的天空现象，也最容易做成"UI 描边"——
// 关键在于：环必须足够宽（真实 0.7~1.2°，这里 0.75°）、必须有色散
//（红内蓝外）、必须有强门控（只在特定高度与天气出现）。
//
// 门控（用户指定"固定高度触发"）：
//   玩家 y > ICE_HALO_MIN_ALTITUDE。取 180 格 —— 主世界海平面 63，
//   这是"雪线/高原"的高度，平原、海边、洞穴永不触发。
//   再叠太阳高度 0°..32°（更高时冰晶折射角关系变了，环会淡到看不见）
//   与降雨抑制（云厚时没有卷层云）。
//
// ⚠ 只在 miss 里画：天空 LUT（sky_atmosphere.comp）分辨率不够，
//   水面/玻璃的反射天空里不会有晕 —— 晕本来就是稀有现象，可接受。
// =============================================================================
#ifndef ICE_HALO_STRENGTH
// 2026-11-30 用户："照着太阳的一圈巨型轮廓还留着，看着很糊" ⇒ 默认**关闭**。
// 那个环就是这里的 22° 冰晕：环峰值 + 环内压暗（ICE_HALO_INSIDE_DIM）会
// 在太阳周围形成"一圈大边界 + 里面一片发糊"，在调小日冕之后特别显眼。
// 代码全部保留，只是强度默认 0（编译期常量 ⇒ 整段被消除，零成本）。
// 想恢复：-DICE_HALO_STRENGTH=0.65（或改回这个数），幻日不受影响。
#define ICE_HALO_STRENGTH 0.0
#endif
#ifndef ICE_HALO_INSIDE_DIM
// 环内压暗幅度。日晕同样满足"环内比环外暗"，但白天天空本身很亮，
// 压过头会显得脏，所以幅度比月晕（0.22）小。
#define ICE_HALO_INSIDE_DIM 0.16
#endif
#ifndef ICE_SUN_DOG_STRENGTH
#define ICE_SUN_DOG_STRENGTH 0.70
#endif
// 2026-11-27 用户：「去掉月亮旁边两个环」——22° 月晕（含环内压暗）与 3°~6° 月华
// 整段默认关闭（编译期常量 0 ⇒ 整块被消除，零成本）。日晕/幻日不受影响。
// 下面三个强度常量保留，仅在 A/B 时 -DMOON_HALO_ENABLE=1 才会用到。
#ifndef MOON_HALO_ENABLE
#define MOON_HALO_ENABLE 0
#endif
#ifndef MOON_HALO_STRENGTH
// 2026-11-17：0.30 -> 0.12。真实月晕的环亮度只有天空背景的 1.5~2 倍，
// 不是"一圈亮带"；配合下面的环内压暗与部分弧淡出，这个量级才像自然现象。
#define MOON_HALO_STRENGTH 0.12
#endif
#ifndef MOON_CORONA_STRENGTH
#define MOON_CORONA_STRENGTH 0.22
#endif
#ifndef MOON_HALO_INSIDE_DIM
// 环内压暗幅度（香港天文台："环内的亮度比环外的弱"）。0 = 关掉这一半。
#define MOON_HALO_INSIDE_DIM 0.22
#endif
#ifndef ICE_HALO_MIN_ALTITUDE
#define ICE_HALO_MIN_ALTITUDE 180.0
#endif

// =============================================================================
// 2026-11-17 22° 晕的剖面（**日晕 / 月晕共用**，观测口径）
//
//   · 光强峰值 22.5°，分布从 20° 延伸到 28°；
//   · 内缘窄（红边相对锐利）、外缘弥散 —— 不是一条等宽的线；
//   · 红 21.54° / 绿 21.84° / 蓝 22.37°，色散仅 0.83°；
//   · **环内的亮度比环外的弱**（冰晶把 22° 以内的光折到环上）。
//
// 旧实现是 1.25° 宽的对称高斯 + 沿环亮度均匀 ⇒ 无论怎么调强度都像描边。
// =============================================================================
vec3 haloRingProfile(float angle, vec3 radiusOffset)
{
    const float peak = 0.39270;         // 22.5°
    vec3 delta = vec3(angle) - (peak + radiusOffset);
    // 非对称：内侧 0.95°、外侧 2.2°（step(delta,0) 在 delta<=0 时取 1）
    vec3 sigma = mix(vec3(0.0384), vec3(0.0166), step(delta, vec3(0.0)));
    vec3 x = delta / sigma;
    return exp(-x * x);
}

// 沿环不均匀：卷层云不匀 ⇒ 常常只有部分弧可见。
// 三条不同频率的正弦在视线方向叠加（低频、平滑、无需纹理），用与云同一个
// 时间轴以 0.02 倍速缓慢漂移，避免逐帧闪烁。
float haloPatchiness(vec3 rayDir, float drift)
{
    const float noise =
        sin(rayDir.x * 5.1 + rayDir.z * 3.7 + 1.3 + drift) * 0.40 +
        sin(rayDir.y * 4.3 - rayDir.x * 2.9 + 2.1 + drift * 0.7) * 0.35 +
        sin(rayDir.z * 6.7 + rayDir.y * 3.1 + 0.7 + drift * 1.3) * 0.25;
    return 0.25 + 0.75 * smoothstep(-0.70, 0.30, noise);
}

// =============================================================================
// 2026-11-30：彩虹从天空 LUT 搬到**逐像素**（用户："很糊，一圈巨型的轮廓还在"）。
//
// 根因是可算的：主虹是 42° 半径、**σ=0.57°（0.010 rad）**的窄带，而
// skyScatteringTex 是 256×128 的地平线密集 equirect —— 天顶附近 1 texel ≈ 2.3°，
// 水平 1.4°。实测（_run_tmp\_bow_lut_test.py）上半球 16384 个 texel 里只有
// 110 个（0.67%）落在环峰上，双线性插值出来的就是"一串点亮/没点亮的 texel
// 连成的环" ⇒ 远看是一圈又糊又带棱的巨型轮廓，近看没有色散。
// 窄带（<1 texel）本来就不该进 LUT —— 同一文件里 22° 冰晕的注释早就写明
// "只在 miss 里画：天空 LUT 分辨率不够"，彩虹漏了这一条。
//
// Only a sunlit shower supports a bow. Use physical rain, independent of
// the artistic sky dimmer, and reject overcast skies via dome transmittance.
#ifndef SKY_RAINBOW_IN_MISS
#define SKY_RAINBOW_IN_MISS 1
#endif
#ifndef SKY_RAINBOW_STRENGTH
#define SKY_RAINBOW_STRENGTH 0.15
#endif

vec3 skyRainbowRadiance(vec3 rayDir, vec3 sunDirArg, float sunElevationArg)
{
#if SKY_RAINBOW_IN_MISS
    float rain = cam.weatherParams.x;
    if(rain <= 0.06 || rain >= 0.46 || cam.weatherParams.y > 0.01 ||
       rayDir.y <= 0.0 || sunElevationArg <= 0.06 || sunElevationArg >= 0.65 ||
       abs(cam.weatherParams.z - 1.0) >= 0.25 || cam.skyParams0.x <= 0.0)
        return vec3(0.0);

    float antiCos = dot(rayDir, -sunDirArg);
    if(antiCos < 0.55 || antiCos > 0.80) return vec3(0.0);
    float sunThrough = cam.cloudParams1.w >= 0.5
        ? textureLod(cloudReflDome, rmissDirToOctUv(sunDirArg), 0.0).a : 1.0;
    if(!(sunThrough > 0.72)) return vec3(0.0);
    float rainSky = smoothstep(0.06, 0.20, rain) * (1.0 - smoothstep(0.22, 0.46, rain)) *
        smoothstep(0.72, 0.96, sunThrough) * (1.0 - smoothstep(0.0, 0.01, cam.weatherParams.y));
    float antiSunAngle = acos(antiCos);

    const vec3 primaryCenter = vec3(0.740, 0.723, 0.707);   // 42.4 / 41.4 / 40.5°
    const vec3 secondaryCenter = vec3(0.888, 0.902, 0.916); // 50.9 / 51.7 / 52.5°

    const vec3 primaryBand = exp(-pow(
        abs(antiSunAngle - primaryCenter) / vec3(0.010), vec3(2.0)));
    const vec3 secondaryBand = exp(-pow(
        abs(antiSunAngle - secondaryCenter) / vec3(0.014), vec3(2.0)));

    const float alexanderDip =
        1.0 - 0.55 * exp(-pow(abs(antiSunAngle - 0.815) / 0.022, 2.0));
    const float lowSunVisibility =
        smoothstep(0.06, 0.16, sunElevationArg) * (1.0 - smoothstep(0.36, 0.65, sunElevationArg));

    const vec3 bow =
        (primaryBand + secondaryBand * 0.28) * alexanderDip *
        lowSunVisibility * rainSky;

    return bow * SKY_RAINBOW_STRENGTH * 0.095;
#else
    return vec3(0.0);
#endif
}

// 环内压暗权重：从 2.6° 起逐步加深、到环的位置（21.5°）归零。
float haloInsideDim(float angle)
{
    return smoothstep(0.045, 0.30, angle) *
        (1.0 - smoothstep(0.30, 0.375, angle));
}

#ifndef ORION_SUNDOG_BRAVAIS_V2
#define ORION_SUNDOG_BRAVAIS_V2 1
#endif

vec3 iceSunDogBravais(vec3 rayDir, vec3 lightDir, vec3 originWorld)
{
    const float dEl = rayDir.y - lightDir.y;
    if(abs(dEl) > 0.14)
    {
        return vec3(0.0);
    }

    vec3 lightAz = normalize(vec3(lightDir.x, 1.0e-5, lightDir.z));
    vec3 rayAz = normalize(vec3(rayDir.x, 1.0e-5, rayDir.z));
    float azAngle = acos(clamp(dot(rayAz, lightAz), -1.0, 1.0));
    if(azAngle < 0.30 || azAngle > 0.85)
    {
        return vec3(0.0);
    }

    // Exact Bravais inclined-prism refraction for 60-deg hexagonal ice plates:
    // n'(e) = sqrt(n^2 - sin^2(e)) / cos(e), min deviation = 2*asin(0.5*n') - pi/3.
    // Red bends least (inner sharp edge ~21.7 deg), blue bends most (~22.3+ deg),
    // and as sun rises, parhelia widen outside the 22-deg halo naturally.
    const float sinEl = clamp(lightDir.y, 0.0, 0.72);
    const float cosEl = sqrt(max(1.0 - sinEl * sinEl, 0.04));
    const vec3 nIce = vec3(1.3070, 1.3116, 1.3175);
    const vec3 nEff = sqrt(max(nIce * nIce - vec3(sinEl * sinEl), vec3(1.0))) / cosEl;
    const vec3 halfN = 0.5 * nEff;
    if(any(greaterThanEqual(halfN, vec3(0.985))))
    {
        return vec3(0.0);
    }
    const vec3 dogAz = 2.0 * asin(clamp(halfN, vec3(0.0), vec3(0.985))) - vec3(1.04719755);

    // Subtle 22-deg halo arc curvature: slightly bends toward the sun above/below solar elevation.
    const float curveShift = 0.55 * (dEl * dEl) / max(dogAz.g, 0.25);
    const float azCurved = azAngle + curveShift;

    const vec3 delta = vec3(azCurved) - dogAz;
    // Softly widen inner cutoff away from dEl=0 so top/bottom melt organically into cirrus clouds.
    const float vSoft = 0.35 * abs(dEl);
    const vec3 sigIn = vec3(0.0115, 0.0125, 0.0140) + vec3(vSoft);
    const vec3 sigOut = vec3(0.028, 0.034, 0.044);
    const vec3 sig = mix(sigOut, sigIn, step(delta, vec3(0.0)));
    const vec3 x = delta / sig;
    const vec3 fringe = exp(-x * x);

    const float vHead = exp(-(dEl * dEl) / (0.025 * 0.025));
    const float vCore = exp(-(dEl * dEl) / (0.015 * 0.015));
    const float vTail = exp(-(dEl * dEl) / (0.016 * 0.016));

    // 1) Dispersed chromatic fringe: crisp red-orange inner edge -> yellow -> pale cyan-blue outer.
    const vec3 chroma = fringe * vec3(1.32, 0.92, 0.86) * vHead;

    // 2) Bright warm-white mock-sun core just outward of the red rim.
    const float dCore = delta.g - 0.004;
    const float sigCore = (dCore < 0.0) ? (0.011 + 0.25 * abs(dEl)) : 0.024;
    const vec3 core = vec3(1.22, 1.13, 1.00) * (exp(-(dCore * dCore) / (sigCore * sigCore)) * vCore);

    // 3) Asymmetric outward horizontal parhelic circle tail fading away from the sun (5..10 deg).
    const float tailIn = smoothstep(-0.002, 0.024, delta.g);
    const float tailEnv = exp(-max(delta.g, 0.0) / 0.105) * tailIn * vTail;
    const vec3 tail = vec3(0.36, 0.38, 0.44) * tailEnv;

    // Couple sundog visibility to real drifting wispy cirrus filaments (asymmetric left/right!).
    const float drift = max(uintBitsToFloat(cam.padding), 0.0) * 0.02;
    float iceVeil = haloPatchiness(rayDir, drift) * 0.50;
    if(cam.highCloudParams0.x >= 0.5 && cam.highCloudParams0.w > 0.0 && rayDir.y > 0.01)
    {
        float height = max(cam.highCloudParams0.y, cam.cloudParams0.x + cam.cloudParams0.y + 3200.0);
        float gap = height - originWorld.y;
        if(gap > 0.0)
        {
            float radius = SKY_HIL_BOTTOM_KM * 1000.0;
            float b = (radius + originWorld.y) * rayDir.y;
            float c = gap * (2.0 * radius + height + originWorld.y);
            float t = c / (sqrt(b * b + c) + b);
            vec2 xz = (originWorld.xz - cam.cloudParams3.xy) + t * rayDir.xz;
            float col = cirrusColumn(xz, t, clamp(cam.cloudParams0.z, 0.0, 1.0));
            iceVeil = mix(0.16 * haloPatchiness(rayDir, drift), 1.0, smoothstep(0.02, 0.38, col));
        }
    }

    return (chroma * 0.70 + core * 0.62 + tail * 0.52) * iceVeil;
}

float iceSunDog(vec3 rayDir, vec3 lightDir)
{
    // 幻日：与太阳**同仰角**、水平方位差 ±22° 的两个亮斑（外侧偏红）。
    // 用水平投影算方位差；rayDir 接近天顶时退化，用 1e-5 兜底
    //（太阳 < 32° 时视线也不会真的到天顶）。
    vec3 lightAz = normalize(vec3(lightDir.x, 1.0e-5, lightDir.z));
    vec3 rayAz = normalize(vec3(rayDir.x, 1.0e-5, rayDir.z));
    float azAngle = acos(clamp(dot(rayAz, lightAz), 0.0, 1.0));

    // 2026-11-17 自查（几何）：幻日位于**角距离 22°** 且与太阳同仰角处，
    // 所以它的**水平方位差**是太阳高度的函数，不是常数：
    //   cos(22°) = cos²(el) + sin²(el)·cos(Δaz)
    //   ⇒ Δaz = acos((cos22° - sin²el) / cos²el)
    // 太阳 0° 时 22.0°、10° 时 22.3°、30° 时 25.4°。原来写死 22° 在太阳
    // 30° 附近会偏近 3.4°（约两个幻日宽度），位置就飘了。
    const float sinEl = clamp(lightDir.y, -1.0, 1.0);
    const float cos2El = max(1.0 - sinEl * sinEl, 1.0e-4);
    const float dogAzimuth = acos(clamp(
        (0.92718385 - sinEl * sinEl) / cos2El, -1.0, 1.0));

    // 2026-11-17 自查（尺寸）：方位 σ 1.2°（FWHM 2.8°）比真实幻日（约 1~2° 宽）
    // 胖了一倍多，观感像两个光球。收到 σ 0.62°（FWHM 1.45°），
    // 竖向保持拉长（真实幻日在仰角方向就是扁长的柱状亮斑）。
    float dAz = (azAngle - dogAzimuth) / 0.0108;           // ±0.62° 宽
    float dEl = (rayDir.y - lightDir.y) / 0.0300;          // ±1.7° 高
    return exp(-dAz * dAz) * exp(-dEl * dEl);
}


void main() {
    payload.hitDistance = -1.0;
    payload.normal = vec3(0.0);

#if RMISS_VISIBILITY_EARLYOUT
    // 2026-11-22 非时域性能优化 #1：可见性/距离探针（GLASS_VISIBILITY=5 /
    // VISIBILITY_ONLY=3 / DISTANCE_ONLY=2）不消费天空/云辐亮度。原路径在
    // 1888 行因 purpose != PRIMARY_SKY 跑满 24 步 Tyndall 3D 云行军 +
    // 完整大气/日月/冰晕，然后在 1902 行将 finalColor 丢弃。
    // 早退保留 hitDistance=-1、normal=0 与 rahit 累积的 albedoPacked（玻璃透射色），
    // 其余尾部字段清零与原尾部逐位一致。回退：-DRMISS_VISIBILITY_EARLYOUT=0。
    {
        const uint missPurpose = payload.state & 0x7u;
        if(missPurpose == 5u || missPurpose == 3u || missPurpose == 2u)
        {
            payload.roughness = 1.0;
            payload.f0Metal = 0.0;
#ifndef ORION_RMISS_SLIM
            payload.emission = vec3(0.0);
#endif
            payload.parallaxRayTravel = 0.0;
            payload.pomSelfShadow = 1.0;
            return;
        }
    }
#endif

    vec3 rayDir = gl_WorldRayDirectionEXT;

    // 2026-10-05 末地天空：本文件所有新分支都包在这个门里，主世界/下界逐字节不变。
    const bool isEnd = abs(cam.weatherParams.z - 3.0) < 0.25;
    vec3 finalColor;
    if(isEnd)
    {
        float px = 2.0*abs(cam.projInverse[1][1])/max(float(gl_LaunchSizeEXT.y),1.0);
        finalColor = endSkyRadiance(normalize(rayDir),px,
            (payload.state & RT_STATE_NO_SUN_GLOW_BIT)==0u);
    }
    else
    {
    // 2026-11-16：太阳与月亮**各自独立**，不再互相取反。
    // 旧实现把 sunDir 在夜间翻成月亮方向 ⇒ 日月互斥、永远满月、白天看不到月亮。
    // 现实里月亮按**月相**沿日轨移动：新月与太阳同向、满月在对日点、上下弦差 90°，
    // 所以"太阳还在、月亮也在"是常态。两者现在各用各的方向，盘面各自按几何判定。
    float sunElevation = getTimeDrivenSunElevation();
    vec3 sunDir = getTimeDrivenSunDirection();

    vec3 moonDir = getTimeDrivenMoonDirection();
    float moonElevation = moonDir.y;



    SkyAtmoParams atmo = skyAtmoFromUbo(cam.atmoParams0, cam.atmoParams1, cam.atmoParams2);
    float camAltKm = max(cam.playerPositionAndWater.y, 0.0) * 0.001;
    float rCamKm = SKY_HIL_BOTTOM_KM + camAltKm + 0.001;
    float horizonMu = skyHilHorizonMu(rCamKm);

    vec3 moonT = skyHilTransmittanceToSun(skyTransmittanceTex, rCamKm, moonDir.y);

    vec3 moonDiskColor = vec3(0.97, 0.95, 0.92) * moonT;
    if(cam.skyModelParams.x > 0.5 && !isEnd)
    {
#if ORION_HIGH_ALT_FIX
        vec3 dynamicMoonDiskTint = mix(vec3(1.18, 0.84, 0.52), vec3(0.96, 0.98, 1.04),
            smoothstep(0.0, 0.24, moonDir.y - horizonMu));
        dynamicMoonDiskTint = mix(vec3(1.0), dynamicMoonDiskTint, exp(-camAltKm / 8.0));
#else
        vec3 dynamicMoonDiskTint = mix(vec3(1.18, 0.84, 0.52), vec3(0.96, 0.98, 1.04), smoothstep(0.0, 0.24, moonDir.y));
#endif
        moonDiskColor *= dynamicMoonDiskTint;
    }
    float diskScale = max(cam.skyParams0.x, 0.0) * atmo.sunIrradianceTOA * 8.5;
#if ORION_MOON_LOOK_V2
    float moonDiskScale = max(cam.skyParams0.x, 0.0) * 0.44;
#else
    float moonDiskScale = max(cam.skyParams0.x, 0.0) * 0.28;
#endif

    vec4 scattering = textureLod(skyScatteringTex,
        skyLutDirectionToUv(rayDir), 0.0);
    vec3 skyColor = max(scattering.rgb, vec3(0.0));
#if ORION_CLOUD_V21
    // Filter scattered light only. Keep the disk, stars and LUT untouched.
    skyColor = sunsetV21(skyColor, rayDir, sunDir, cam.weatherParams.xyz, cam.skyModelParams.x, false);
#if ORION_CLOUD_V23B
    skyColor = sunrise23(skyColor, rayDir, sunDir, cam.weatherParams.xyz, cam.skyModelParams.x, false);
#endif
#endif
    float skyAureoleRatio = clamp(scattering.a, 0.0, 1.0);

    // Keep the moon readable without magnifying it with the solar diameter UI.
    const float moonRadius = 0.01876048; // sin(2.15 degrees / 2)
    float skyPixel = 2.0*abs(cam.projInverse[1][1])/max(float(gl_LaunchSizeEXT.y),1.0);
#if ORION_HIGH_ALT_FIX
    float moonAboveHorizon = step(horizonMu - moonRadius * 1.5, moonElevation);
#else
    float moonAboveHorizon = step(0.0, moonElevation);
#endif
    float moonCoverage = 0.0;
    if(!isEnd && moonAboveHorizon > 0.5 && dot(rayDir, moonDir) > 0.9994)
    {
        moonCoverage = evaluateMoonCoverage(rayDir, moonDir, moonRadius, skyPixel);
    }

    // 2026-10-06 极光（雪地 / 云杉群系）：纯天空层叠加。夜间 / 雨雪 / 维度的门控
    // 与帘幕画法都在 aurora_common.glsl 里，这里只加一项辐射。非寒冷群系强度为 0
    // ⇒ 加 vec3(0) 在主世界之外逐位不变。
    skyColor += 0.35 * evaluateAurora(rayDir, sunElevation);

    // 夜间星空：太阳沉入地平线后渐显，随恒星时旋转
    float nightFactor = smoothstep(0.08, -0.15, sunElevation);
    // 拂晓时天已经在亮，星必须比夜里淡；否则紫玫瑰色天幕上还压着一片亮星。
    nightFactor *= mix(1.0, PREDAWN_STAR_FADE, twilightPredawnWeight(sunElevation));
    // 2026-09-30 P1 雨天：星随雨隐没（穹顶散射已在 sky_atmosphere 压暗，
    // 这里补非穹顶成分）。雨天能量 0.05 ≈ 原版"雨中看不见星"。
#if ORION_HIGH_ALT_FIX
    float weatherAltFade = 1.0 - smoothstep(4.0, 12.0, camAltKm);
    float rainCelestial = mix(1.0, 0.05, clamp(cam.weatherParams.x, 0.0, 1.0) * weatherAltFade);
#else
    float rainCelestial = mix(1.0, 0.05, clamp(cam.weatherParams.x, 0.0, 1.0));
#endif
    float dynamicTwilightStar = (cam.skyModelParams.x > 0.5 && !isEnd)
        ? smoothstep(0.05, -0.055, sunDir.y) * smoothstep(0.06, 0.36, rayDir.y) * 0.55
        : 0.0;
    float effStarFactor = max(nightFactor, dynamicTwilightStar);
#if ORION_HIGH_ALT_FIX
    if(!isEnd && camAltKm > 14.0)
    {
        float highAltStarBoost = smoothstep(14.0, 34.0, camAltKm);
        float skyLumaHere = dot(skyColor, vec3(0.2126, 0.7152, 0.0722));
        float darkSkyGate = 1.0 - smoothstep(0.0015, 0.025, skyLumaHere);
        float sunGlareMask = 1.0 - smoothstep(0.92, 0.995, dot(rayDir, sunDir)) * smoothstep(-0.05, 0.05, sunElevation);
        effStarFactor = max(effStarFactor, highAltStarBoost * darkSkyGate * sunGlareMask * 0.85);
    }
#endif
    if(effStarFactor > 0.001 && cam.skyParams0.w > 0.001)
    {
#if ORION_HIGH_ALT_FIX
        float altStarT = smoothstep(1.0, 12.0, camAltKm);
        float groundHorizFade = smoothstep(-0.05, 0.18, rayDir.y);
        float spaceHorizFade = smoothstep(horizonMu + 0.004, horizonMu + 0.055, rayDir.y);
        float horizonFade = mix(groundHorizFade, spaceHorizFade, altStarT);
#else
        float horizonFade = smoothstep(-0.05, 0.18, rayDir.y);
#endif
        vec3 stars;
        if(STAR_MAP_ENABLED)
        {
            // 末地的星空与银河同一个 2× 速率；非末地传 1.0（常量折叠后与旧代码一致）。
            stars = evaluateStarMapRate(rayDir, isEnd ? END_SKY_SPIN_RATE : 1.0);
        }
        else
        {
            float density = evaluateStarField(rayDir);
            vec3 starColor = mix(vec3(0.55, 0.65, 0.95), vec3(1.0, 0.92, 0.78),
                hash13(floor(rayDir * 90.0)) * 0.6);
            stars = starColor * density * 1.5;
        }
        // 末地的银河子图里本来就含星点，程序化星场只作为很淡的叠加
        // （END_STAR_STRENGTH；非末地乘 1.0，逐位不变）。
#if ORION_MOON_LOOK_V2
        float visibleStars = isEnd ? 1.0 : (1.0 - moonCoverage);
#else
        float visibleStars = isEnd ? 1.0 : 1.0-smoothstep(0.99980,0.99985,dot(rayDir,moonDir));
#endif
        skyColor += visibleStars * stars * effStarFactor * horizonFade * cam.skyParams0.w * 0.35 *
            rainCelestial * (isEnd ? END_STAR_STRENGTH : 1.0);
    }

    float moonDaylightDim = mix(1.0, moonDaylightDimUi(),
        smoothstep(-0.03, 0.10, sunDir.y));

    // Outer support <= 0.075 radians. Do no solar LUT work outside it.
    vec3 sunDisk = vec3(0.0);
    if(!isEnd && dot(rayDir,sunDir) > 0.997 && diskScale > 0.0)
    {
        bool cameraSun = (payload.state & 0x7u) == RT_PURPOSE_PRIMARY_SKY &&
                         (payload.state & RT_STATE_NO_SUN_GLOW_BIT) == 0u;
        sunDisk = diskScale * evaluateSolarDisk(rayDir,sunDir,rCamKm,skyPixel,
                                               skyAureoleRatio,cameraSun);
    }

    vec3 moonDisk = vec3(0);
    // The projected disk alone would also match the antipodal direction.
    if(!isEnd && moonAboveHorizon > 0.5 && dot(rayDir,moonDir) > 0.9994)
    {
#if ORION_HIGH_ALT_FIX
        float moonAaHoriz = max(0.55 * skyPixel, 0.015 * moonRadius);
        float moonHorizonClip = smoothstep(horizonMu - moonAaHoriz, horizonMu + moonAaHoriz, rayDir.y);
#else
        float moonHorizonClip = 1.0;
#endif
        moonDisk = moonDiskColor * evaluateMoonSurface(rayDir,moonDir,sunDir,moonRadius,skyPixel)
                 * moonDiskScale * moonDaylightDim * moonHorizonClip;
    }

    sunDisk *= rainCelestial;
    moonDisk *= rainCelestial;
    // 月食：可见盘整体消失（全食时 sunDot 的 softstep 值再乘 0 —— 抗锯齿边缘
    // 也一起收掉，不会留下"细线太阳"）。

#if GI_SKIP_SUN_DISK || WATER_SKY_SUN_OCCLUSION
    // MIS-A：GI 射线不计日盘（置位者见 rt_test.rgen 的 GI 回路 trace 点）。
    // 2026-10-22：阴影水面的反射射线也置这一位（同一次水面太阳透射）。
    // 放在日盘全部调制之后、合成之前：只影响这一段，日冕瓣由 bit 15 单独处理。
    // 2026-11-16：月盘一并压制 —— GI 的夜间 NEE 就是对月亮方向的 delta 采样，
    // 留着月盘会把同一份光重复计一次。
    if((payload.state & RT_STATE_NO_SUN_DISK_BIT) != 0u)
    {
        sunDisk = vec3(0.0);
        moonDisk = vec3(0.0);
    }
#endif
    // 2026-12-01: Solar aureole is now computed purely by Cornette-Shanks Mie scattering in SkyView LUT.
    vec3 sunGlow = vec3(0.0);
    // A soft silver rim and broad blue aureole, composited behind clouds.
    // Keep the texture and the dark side of a crescent free of additive glow.
    float moonCos = dot(rayDir, moonDir);
#if ORION_MOON_LOOK_V2
    if(!isEnd && moonAboveHorizon > 0.5 && moonCos > 0.80 && sunElevation < 0.02 &&
       (payload.state & RT_STATE_NO_SUN_GLOW_BIT) == 0u)
    {
        float phase = clamp(0.5 - 0.5 * dot(sunDir, moonDir), 0.0, 1.0);
        float night = 1.0 - smoothstep(-0.16, 0.02, sunElevation);
        float moonAboveHalo = smoothstep(horizonMu - moonRadius, horizonMu + 0.09, moonElevation);
        float visibility = night * moonAboveHalo *
            phase * rainCelestial * moonDaylightDim * clamp(moonDiskScale / 0.44, 0.0, 1.5);
        float angDist = acos(clamp(moonCos, -1.0, 1.0));
        float dRim = max(angDist - moonRadius, 0.0);
        // Atmospheric lunar aureole vanishes with altitude; in space only a tight micro-glare remains.
        float atmoAerosol = exp(-camAltKm / 2.4);
        float atmoAir = exp(-camAltKm / 9.0);
        // Seamless (1 - moonCoverage) boundary eliminates the dark drop-shadow moat around the limb.
        float outsideMoon = 1.0 - moonCoverage;
        vec3 northH = vec3(0.0, SOLAR_LATITUDE_SIN, -SOLAR_LATITUDE_COS);
        vec3 eastH = cross(moonDir, northH);
        vec2 rimDir2 = vec2(dot(rayDir, eastH), dot(rayDir, northH));
        float rimLen = length(rimDir2);
        float litSide = 1.0;
        if(rimLen > 1.0e-5)
        {
            float sunEast = dot(sunDir, eastH);
            float cSide = dot(rimDir2 / rimLen, vec2(sunEast >= 0.0 ? 1.0 : -1.0, 0.0));
            litSide = mix(1.0, smoothstep(-0.55, 0.65, cSide), (1.0 - phase) * 0.85);
        }
        float opticalGlare = 0.011 * exp(-dRim / (moonRadius * 0.48)) * (0.35 + 0.65 * atmoAir);
        float atmoInner = 0.022 * exp(-dRim / 0.032) * atmoAerosol;
        float atmoOuter = 0.0055 * exp(-dRim / 0.145) * (0.65 * atmoAerosol + 0.35 * atmoAir);
        float haloAbovePlanet = smoothstep(horizonMu - 0.01, horizonMu + 0.015, rayDir.y);
        vec3 tint = mix(vec3(1.04, 0.92, 0.80), vec3(0.84, 0.92, 1.06),
            smoothstep(0.02, 0.32, moonElevation - horizonMu));
        sunGlow += moonDiskColor * visibility * outsideMoon * litSide * haloAbovePlanet *
            ((opticalGlare + atmoInner) * tint + atmoOuter * vec3(0.62, 0.78, 1.06));
    }
#else
    if(!isEnd && moonElevation > 0.0 && moonCos > 0.80 && sunElevation < 0.02 &&
       (payload.state & RT_STATE_NO_SUN_GLOW_BIT) == 0u)
    {
        float phase = clamp(0.5 - 0.5 * dot(sunDir, moonDir), 0.0, 1.0);
        float night = 1.0 - smoothstep(-0.16, 0.02, sunElevation);
        float visibility = night * smoothstep(0.0, 0.09, moonElevation) *
            phase * rainCelestial * moonDaylightDim * clamp(moonDiskScale / 0.28, 0.0, 1.5);
        float d2 = max(2.0 * (1.0 - moonCos), 0.0);
        float rim = smoothstep(moonRadius * moonRadius * 0.94, moonRadius * moonRadius * 1.18, d2);
        float inner = 0.052 * exp2(-d2 * 760.0) + 0.020 * exp2(-d2 * 107.0);
        float outer = 0.006 * exp2(-d2 * 21.0);
        vec3 tint = mix(vec3(1.06, 0.90, 0.75), vec3(0.78, 0.90, 1.12),
            smoothstep(0.02, 0.32, moonElevation));
        sunGlow += moonDiskColor * visibility * rim *
            (inner * tint + outer * vec3(0.56, 0.76, 1.08));
    }
#endif
#if WATER_SKY_SUN_OCCLUSION
    if((payload.state & RT_STATE_NO_SUN_GLOW_BIT) != 0u)
    {
        if(!isEnd)
        {
            skyColor *= 1.0 - skyAureoleRatio;
        }
    }
#endif

    finalColor = skyColor + sunDisk + moonDisk + sunGlow;
    // 2026-11-30：彩虹（逐像素窄带，见 skyRainbowRadiance 的注释）。
    if(!isEnd)
    {
        finalColor += skyRainbowRadiance(rayDir, sunDir, sunElevation);
    }

    // =====================================================
    // 2026-11-16 冰晕 / 幻日 / 月晕 / 月华（常量与成因见本文件上方）
    // =====================================================
    if(!isEnd)
    {
        const float haloPlayerAltitude = max(cam.playerPositionAndWater.y, 0.0);
        float haloAltitudeGate = smoothstep(ICE_HALO_MIN_ALTITUDE,
            ICE_HALO_MIN_ALTITUDE + 50.0, haloPlayerAltitude);
#if ORION_HIGH_ALT_FIX
        // Ice-crystal sundogs/halos only exist inside tropospheric cirrus layers; fade out before stratosphere/space.
        haloAltitudeGate *= 1.0 - smoothstep(4500.0, 9500.0, haloPlayerAltitude);
#endif
        if(haloAltitudeGate > 0.0)
        {
            const float haloRainGate = 1.0 - smoothstep(0.05, 0.30,
                clamp(cam.weatherParams.x, 0.0, 1.0));
            const float haloSunGate = smoothstep(0.0, 0.05, sunElevation) *
                (1.0 - smoothstep(0.32, 0.55, sunElevation));
            const float iceGate = haloAltitudeGate * haloRainGate * haloSunGate;
            if(iceGate > 0.0)
            {
                const float sunAngle = acos(clamp(dot(rayDir, sunDir), -1.0, 1.0));

                // 2026-11-30：STRENGTH=0 时整段（环 + 环内压暗）被消除。
                // 环内压暗必须一起关 —— 只把环的加性项清零、留着压暗，太阳周围
                // 仍会是一片被抽走亮度的圆盘 + 一圈可见边界，就是用户说的"很糊"。
                if(ICE_HALO_STRENGTH > 0.0)
                {
                    // 22° 环：真实色散（相对峰值 22.5° 的逐通道偏移）。
                    // 太阳强 ⇒ 色比月晕明显得多，这就是日晕留彩色、月晕纯白的原因。
                    const vec3 sunHalo = haloRingProfile(sunAngle,
                        vec3(-0.0167, -0.0115, -0.0023));
                    const float sunPatch = haloPatchiness(rayDir,
                        max(uintBitsToFloat(cam.padding), 0.0) * 0.02);

                    finalColor += sunHalo * sunPatch * vec3(1.00, 0.955, 0.92) *
                        (ICE_HALO_STRENGTH * iceGate);
                    // 环内压暗：让环"从天空里长出来"，而不是贴上去的描边。
                    finalColor *= 1.0 - ICE_HALO_INSIDE_DIM *
                        haloInsideDim(sunAngle) * iceGate;
                }

                // 幻日：太阳越低越亮（高太阳时幻日升高并变淡）。
                const float dogGate = iceGate *
                    (1.0 - smoothstep(0.10, 0.34, sunElevation));
#if ORION_SUNDOG_BRAVAIS_V2
                if(dogGate > 0.001)
                {
                    vec3 dogSunT = skyHilTransmittanceToTop(skyTransmittanceTex, rCamKm, max(horizonMu, sunDir.y));
                    finalColor += iceSunDogBravais(rayDir, sunDir, gl_WorldRayOriginEXT) *
                        dogSunT * (ICE_SUN_DOG_STRENGTH * 0.65 * dogGate);
                }
#else
                finalColor += iceSunDog(rayDir, sunDir) *
                    vec3(1.00, 0.93, 0.85) * (ICE_SUN_DOG_STRENGTH * dogGate);
#endif
            }
        }

        // 月晕（22° 冰晶环）与月华（corona，几度的衍射环）。
        //
        // 2026-11-17 按实际观测口径重写（用户："生硬的环，太抢眼"）。
        // 权威描述（香港天文台 / 大气物理词条）：
        //   · 光强峰值 22.5°，分布从 20° 延伸到 28° —— 不是一条 1° 宽的线；
        //   · 内缘窄、外缘弥散（红 21.54° / 蓝 22.37°，色散只有 0.83°，
        //     混合后**基本是白色**，只有很强时才看得出内红外蓝）；
        //   · **环内的亮度比环外的弱** —— 冰晶把 22° 以内的光折到环上，
        //     内侧被"抽走"了亮度。这是让晕融进天空、而不是贴在天空上的
        //     关键，只靠加亮环永远画不出这个对比；
        //   · 卷层云不均匀 ⇒ 常常只有**部分弧**可见。
        //
        // 旧实现是 1° 宽的对称亮环 + 沿环亮度均匀 ⇒ 必然像描边。
        if(MOON_HALO_ENABLE != 0 && sunElevation < 0.0 && moonElevation > 0.10)
        {
            const float moonHaloGate =
                smoothstep(0.10, 0.24, moonElevation) *
                (1.0 - smoothstep(0.55, 0.80, moonElevation));
            if(moonHaloGate > 0.0)
            {
                const float moonAngle = acos(clamp(dot(rayDir, moonDir), -1.0, 1.0));

                // ① 环剖面（与日晕共用）：峰值 22.5°、内窄外宽。
                //    月晕传全零偏移 ⇒ 三通道同半径 ⇒ **纯白**（月光太弱，
                //    肉眼无色觉；色散本身也只有 0.83°）。
                const vec3 moonHalo = haloRingProfile(moonAngle, vec3(0.0));

                // ② 沿环不均匀 ⇒ 常常只有部分弧可见。
                const float moonPatch = haloPatchiness(rayDir,
                    max(uintBitsToFloat(cam.padding), 0.0) * 0.02);

                // ③ 极轻的冷暖（最多 ~5%）：内偏暖、外偏冷。
                const vec3 moonHue = mix(vec3(1.00, 0.975, 0.955),
                    vec3(0.955, 0.975, 1.00),
                    smoothstep(0.378, 0.396, moonAngle));

                finalColor += moonHue * (moonHalo * moonPatch *
                    MOON_HALO_STRENGTH * moonHaloGate);

                // ④ 环内压暗（真实晕最容易被漏掉的那一半）。
                finalColor *= 1.0 - MOON_HALO_INSIDE_DIM *
                    haloInsideDim(moonAngle) * moonHaloGate;

                // 月华（corona）：3.2°~5.7° 的衍射环。离月亮近、相对亮度高，
                // 是少数**肉眼能看出色彩**的月面现象 —— 但也很淡。饱和度压低，
                // 以白为主，只留很轻的冷暖倾向。
                if(moonAngle > 0.050 && moonAngle < 0.105)
                {
                    const float coronaInner = smoothstep(0.055, 0.075, moonAngle);
                    const float coronaOuter = 1.0 - smoothstep(0.075, 0.100, moonAngle);
                    const vec3 coronaHue = mix(vec3(0.88, 0.92, 1.00),
                        vec3(1.00, 0.92, 0.84),
                        smoothstep(0.060, 0.095, moonAngle));
                    finalColor += coronaHue *
                        (coronaInner * coronaOuter * MOON_CORONA_STRENGTH * moonHaloGate);
                }
            }
        }
    }



#ifndef RMISS_SKIP_CLOUDS
    // Put the sheet behind the low cloud dome and the primary compute composite.
    if((payload.state & 0x7u) == RT_PURPOSE_PRIMARY_SKY ||
       (payload.state & RT_STATE_GI_SKIP_CLOUDS_BIT) == 0u)
    {
        finalColor += noctilucentRadiance(gl_WorldRayOriginEXT, rayDir, sunDir,
            atmo.sunIrradianceTOA, skyPixel);
        finalColor = compositeCirrus(finalColor, gl_WorldRayOriginEXT, rayDir,
            sunDir, moonDir, atmo.sunIrradianceTOA, max(scattering.rgb,vec3(0.0)));
    }
    // 次级光线保留 Tyndall 云行军；主光线天空像素与漫反射 GI 跳过。
    if((payload.state & 0x7u) != RT_PURPOSE_PRIMARY_SKY &&
       (payload.state & RT_STATE_GI_SKIP_CLOUDS_BIT) == 0u)
    {
        vec4 cloudResult = sampleVolumetricClouds(
            gl_WorldRayOriginEXT,
            rayDir,
            skyDirectIsSun(sunElevation) ? sunDir : moonDir);
#if ORION_CLOUD_V21
        cloudResult.rgb = sunsetV21(cloudResult.rgb, rayDir, sunDir, cam.weatherParams.xyz, cam.skyModelParams.x, true);
#if ORION_CLOUD_V23B
        cloudResult.rgb = sunrise23(cloudResult.rgb, rayDir, sunDir, cam.weatherParams.xyz, cam.skyModelParams.x, true);
#endif
#endif
        finalColor = finalColor * cloudResult.a + cloudResult.rgb;
    }
    else if((payload.state & 0x7u) != RT_PURPOSE_PRIMARY_SKY &&
            cam.skyModelParams.x > 0.5 &&
            abs(cam.weatherParams.z - 1.0) < 0.25 &&
            cam.cloudParams1.w >= 0.5 &&
            rayDir.y > -0.02)
    {
        // Dynamic SkyLight Cloud-GI Capture (1-tap octahedral dome, zero raymarch)
        vec4 dome = textureLod(cloudReflDome, rmissDirToOctUv(rayDir), ORION_CLOUD_GI_DOME_LOD);
        dome.rgb = clamp(mix(dome.rgb, vec3(0.0), bvec3(isnan(dome.rgb.x), isnan(dome.rgb.y), isnan(dome.rgb.z))), vec3(0.0), vec3(64.0));
        dome.a = clamp(dome.a, 0.0, 1.0);
#if ORION_CLOUD_V21
        dome.rgb = sunsetV21(dome.rgb, rayDir, sunDir, cam.weatherParams.xyz, cam.skyModelParams.x, true);
#if ORION_CLOUD_V23B
        dome.rgb = sunrise23(dome.rgb, rayDir, sunDir, cam.weatherParams.xyz, cam.skyModelParams.x, true);
#endif
#endif
        finalColor = finalColor * dome.a + dome.rgb;
    }
#else
    // rt_test_nocloud.rmiss (GI / SHaRC): in Dynamic mode, capture clouds into SkyLight GI via 1-tap dome
    if((payload.state & 0x7u) != RT_PURPOSE_PRIMARY_SKY &&
       cam.skyModelParams.x > 0.5 &&
       abs(cam.weatherParams.z - 1.0) < 0.25 &&
       cam.cloudParams1.w >= 0.5 &&
       rayDir.y > -0.02)
    {
        vec4 dome = textureLod(cloudReflDome, rmissDirToOctUv(rayDir), ORION_CLOUD_GI_DOME_LOD);
        dome.rgb = clamp(mix(dome.rgb, vec3(0.0), bvec3(isnan(dome.rgb.x), isnan(dome.rgb.y), isnan(dome.rgb.z))), vec3(0.0), vec3(64.0));
        dome.a = clamp(dome.a, 0.0, 1.0);
#if ORION_CLOUD_V21
        dome.rgb = sunsetV21(dome.rgb, rayDir, sunDir, cam.weatherParams.xyz, cam.skyModelParams.x, true);
#if ORION_CLOUD_V23B
        dome.rgb = sunrise23(dome.rgb, rayDir, sunDir, cam.weatherParams.xyz, cam.skyModelParams.x, true);
#endif
#endif
        finalColor = finalColor * dome.a + dome.rgb;
    }
#endif
    } // standard sky
    // Preserve RGB transmission accumulated by GLASS_VISIBILITY Any-Hit.
    // Ordinary sky/environment rays still receive the physical sky colour.
    if((payload.state & 0x7u) != 5u)
    {
        // 2026-10-31：天空是 HDR（旧档 vec3 clamp 到 2.5），必须走带缩放的车道，
        // 否则 packUnorm4x8 会把 >1 的部分削成 1.0 ⇒ 天空整体变暗变平。
        // 解码在 hit_payload.glsl 的 unpackAlbedoUnorm（alpha 车道还原缩放）。
        payload.albedoPacked = packSkyRadianceUnorm(finalColor);
    }
    // Deferred mode: these resets happen in the ray-generation dispatcher, which
    // owns the local HitPayload; the identity payload has no such fields.
    payload.roughness = 1.0;
    payload.f0Metal = 0.0;
#ifdef ORION_RMISS_SLIM
    // 2026-11-17 P4（开关 ORION_RMISS_SLIM，默认 0）：miss 分支下游只消费
    // albedoPacked（天空辐亮度）；emission 的全部读取点都在 hitDistance>=0 的命中
    // 分支内（逐字段对照见交付文档 11-优化落地-P4P2P1-2026-11-17.md），miss 产物
    // 不消费它。开关开启时跳过这次约定值写入；关闭档与基线逐位一致。
#else
    payload.emission = vec3(0.0);
#endif
    payload.parallaxRayTravel = 0.0;
    payload.pomSelfShadow = 1.0;

    // 2026-10-09 运动矢量：显式清零。
    // payload 在同一像素内被多次 traceRay 复用，miss 不清零就会把**上一次命中**的
    // 位移留在里面。rgen 侧虽然用 `primaryHitDistance >= 0` 把 miss 排除在外
    // （rmiss 会把 hitDistance 设成 -1.0），但"靠下游判据兜住未初始化值"不该是
    // 唯一防线 —— 这里补齐是零成本的确定行为。
}
#endif // !(defined(RMISS_SKIP_CLOUDS) && RMISS_NOCLOUD_SLIM_R8)
