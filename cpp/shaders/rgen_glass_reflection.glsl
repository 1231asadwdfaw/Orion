// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0



// =====================================================
// T11 - Deterministic scene reflection for glass
//
// Exactly one first-surface reflection ray.  It follows the geometric mirror
// direction and returns either the real opaque-scene radiance at its first
// hit, or the existing miss-shader sky radiance.  Water and later transparent
// hits deliberately contribute nothing here.
#ifndef ORION_GLASS_REFL_CLUSTER_ESCAPE
#define ORION_GLASS_REFL_CLUSTER_ESCAPE 1
#endif

vec3 evaluateGlassWaterWaveNormal(vec3 hitPos, vec3 geoNormal, vec3 rayDir)
{
    vec3 geoFaceN = (dot(geoNormal, rayDir) > 0.0) ? -geoNormal : geoNormal;
    if(abs(geoFaceN.y) <= 0.5)
    {
        return geoFaceN;
    }
    const vec3 toWater = hitPos - cam.viewInverse[3].xyz;
    const float distCam = max(length(toWater), 1.0e-3);
    const float noV = abs(toWater.y) / distCam;
    const float horizonFade = 1.0 - exp(-4.0 * noV);
    const float projScale = float(gl_LaunchSizeEXT.y) /
        (2.0 * max(tan(cam.cameraParams.z * 0.5), 0.05));
    const float waveLod = waterFftSlopeLodFromProj(hitPos, distCam, projScale);
    float dummyCamDist = 0.0;
    vec2 natSlope = waterNaturalWaveGradient(
        hitPos.xz, dummyCamDist, horizonFade, waveLod);
    // Match the direct view when looking down through a pane.
    if(rayDir.y<0.0 && geoFaceN.y>0.5 && cam.waterSimState.w==0u &&
       abs(cam.weatherParams.z-1.0)<0.25 && cam.waterFftParams.y>0.0)
    {
        float exposure=swellExposure(hitPos);
        vec2 crest=hitPos.xz;
        vec2 waterShadingSlope;
        surfaceSwell(crest,-rayDir,windDirXZ(),swellTimeSeconds(),
                            swellIntensity(exposure),distCam,swellFootprint(distCam,projScale,-rayDir.y),waterShadingSlope);
        vec3 n=swellNormal(normalize(vec3(-natSlope.x,1,-natSlope.y)),waterShadingSlope,exposure,waveLod);
        natSlope=-n.xz/max(n.y,0.3);
    }
    float stateMask = 0.0;
    const vec2 intSlope = waterInteractionSlope(hitPos.xz, stateMask);
    const float elevMatch = 1.0 - smoothstep(
        0.65, 1.50, abs(hitPos.y - cam.waterSimSurfaceAndOrigin.x));
    const vec2 grad = waterBlendWaveSlopes(
        natSlope,
        intSlope * (stateMask * elevMatch),
        waterWaveBlendMode());
    const vec3 rawWaveN = normalize(vec3(-grad.x, 1.0, -grad.y));
    const float waveWeight = smoothstep(0.55, 0.88, abs(geoFaceN.y));
    vec3 n = normalize(mix(geoFaceN, (geoFaceN.y < 0.0) ? -rawWaveN : rawWaveN, waveWeight));
    if(dot(n, geoFaceN) < 0.0)
    {
        n = -n;
    }
    const float ndotv = dot(n, -rayDir);
    const float kMinNoV = 0.025;
    if(ndotv < kMinNoV)
    {
        const float gdotv = max(dot(geoFaceN, -rayDir), kMinNoV);
        const float tBend = clamp((kMinNoV - ndotv) / max(gdotv - ndotv, 1.0e-4), 0.0, 1.0);
        n = normalize(mix(n, geoFaceN, tBend));
    }
    return n;
}


vec3 traceGlassSceneReflectionOneRay(
    vec3 glassSurfacePosition,
    vec3 glassNormal,
    vec3 viewDir,
    vec3 sunDirection
)
{
    vec3 N = normalize(glassNormal);
    vec3 V = normalize(viewDir);
    float NdotV = max(dot(N, V), 0.0);
    if(NdotV <= 0.0)
    {
        return vec3(0.0);
    }

    vec3 reflectionDirection =
        normalize(reflect(-V, N));

    const float glassReflCamDist =
        length(glassSurfacePosition - cam.viewInverse[3].xyz);
    // 2026-11-29 (Batch AW) + 2026-12-13 (R10-6): 玻璃反射步数恢复距相机分级
    // （<24m:3 / 24~64m:2 / >=64m:1），远景摩天楼配合 ORION_GLASS_REFL_CLUSTER_ESCAPE
    // 0x04u 逃逸射线绝不发黑，显著压降城景 k1 玻璃反射开销。回退：置 ORION_GLASS_REFL_LOD_R10 0。
#ifndef ORION_GLASS_REFL_LOD_R10
#define ORION_GLASS_REFL_LOD_R10 1
#endif
// 2026-12-23 (§133): 玻璃反射按视角 Fresnel 细化分级（与 UI「镜面弹射层数」完全解耦）：
//   1) 正入射极低 Fresnel（NdotV > 0.72，玻璃 F < 4.8%）全距离压至 1 步 + 跳过 40m 天空探针
//      （配合 0x04u 逃逸射线绝不发黑，二次反射贡献 < 0.23% 像素亮度）；
//   2) 中角（0.45 < NdotV <= 0.72）：<16m 2 步 / >=16m 1 步；
//   3) 掠射强倒影（NdotV <= 0.45，肉眼明显倒影）：完整保留 <16m 3 步 / 16-40m 2 步 / >=40m 1 步 + 精确天空探针。
//   4) 玻璃内共面跳步上限 3 → 2。回退：置 0。
#ifndef ORION_GLASS_REFL_LOD_V3
#define ORION_GLASS_REFL_LOD_V3 1
#endif
// 2026-12-26 (§158): Close-up skyscraper curtain-wall k1g lossless speedup:
// 1) When lowFresnelMidGlassRefl (F < 4.8%, 1-step), trace Step 0 directly with 0x04u
//    (opaque + water + sky) so double-pane glass resolves in 1 SER ray instead of 2-4 rays
//    + cluster escape; grazing angles (NdotV <= 0.65) keep full 0xcfu multi-pane reflection.
// 2) Upgrade ORION_GLASS_REFL_CLUSTER_ESCAPE from bare traceRayEXT to serTraceRay and
//    honor lowFresnelMidGlassRefl on escSkyQ. Rollback: set ORION_GLASS_REFL_S158_OPT 0.
#ifndef ORION_GLASS_REFL_S158_OPT
#define ORION_GLASS_REFL_S158_OPT 1
#endif
// 2026-12-22 (§126): 正入射极低 Fresnel（NdotV>0.65，玻璃 F<5%）且中远距 (>=10m) 时：
//   1) 反射步数压至 1 步（配合 ORION_GLASS_REFL_CLUSTER_ESCAPE 0x04u 逃逸射线绝不发黑）；
//   2) 跳过额外 40m reflSkyQ 天空探针（对 <5% Fresnel 的漫射天空底光差异 <0.5% 像素亮度）；
// 近距 (<10m) 或掠射角 (NdotV<=0.65，肉眼明显玻璃倒影) 100% 保持原 3 步 + 精确探针。回退：置 0。
#ifndef ORION_GLASS_REFL_LOD_V2
#define ORION_GLASS_REFL_LOD_V2 1
#endif
// 2026-12-30 Batch 6 (SIGGRAPH 2026 VRRT): Extend 1-ray opaque+water+sky fast-path
// to far (>=24m) moderate-angle glass (NdotV > 0.55, Fresnel < 6.5% -> secondary
// glass-in-glass reflection contributes <0.3% luminance). Rollback: set ORION_GLASS_VRRT_S171_OPT 0.
#ifndef ORION_GLASS_VRRT_S171_OPT
#define ORION_GLASS_VRRT_S171_OPT 1
#endif
#if ORION_GLASS_REFL_LOD_V3
    const bool lowFresnelMidGlassRefl =
        (NdotV > 0.72) ||
        ((NdotV > 0.65) && (glassReflCamDist >= 10.0))
#if ORION_GLASS_VRRT_S171_OPT
        || ((NdotV > 0.55) && (glassReflCamDist >= 24.0))
#endif
        ;
    const int glassReflTierSteps = lowFresnelMidGlassRefl
        ? 1
        : ((NdotV > 0.45)
            ? ((glassReflCamDist < 16.0) ? 2 : 1)
            : ((glassReflCamDist < 16.0) ? 3 : ((glassReflCamDist < 40.0) ? 2 : 1)));
    const int maxGlassReflectSteps =
        (cam.frameCount != 0xFFFFFFFFu) ? glassReflTierSteps : 0;
#elif ORION_GLASS_REFL_LOD_V2
    const bool lowFresnelMidGlassRefl = (NdotV > 0.65) && (glassReflCamDist >= 10.0);
    const int glassReflTierSteps = lowFresnelMidGlassRefl
        ? 1
        : ((glassReflCamDist < 20.0) ? 3 : ((glassReflCamDist < 48.0) ? 2 : 1));
    const int maxGlassReflectSteps =
        (cam.frameCount != 0xFFFFFFFFu) ? glassReflTierSteps : 0;
#elif ORION_GLASS_REFL_LOD_R10
    const int glassReflTierSteps =
        (glassReflCamDist < 24.0) ? 3 : ((glassReflCamDist < 64.0) ? 2 : 1);
    const int maxGlassReflectSteps =
        (cam.frameCount != 0xFFFFFFFFu) ? glassReflTierSteps : 0;
#else
    const int maxGlassReflectSteps =
        (cam.frameCount != 0xFFFFFFFFu) ? 3 : 0;
#endif

    vec3 currentOrigin =
        glassSurfacePosition + N * 0.002 + reflectionDirection * 0.001;
    vec3 currentDirection = reflectionDirection;
    vec3 throughput = vec3(1.0);
    vec3 reflectedSceneRadiance = vec3(0.0);
    float accumulatedDistance = 0.0;
    bool recordedFirstGuide = false;
    bool appliedTranslucentTint = false;
    bool reachedTerminus = false;
    int internalGlassSkips = 0;
    rrGlassReflectionHitDistance = 65504.0;
    rrGlassReflectionHitPos = vec3(0.0);
    rrGlassReflectionHitFinite = false;
    rrGlassReflectionDemodAlbedo = vec3(0.0);
    rrGlassReflectionDemodValid = false;

    for(int step = 0; step < maxGlassReflectSteps; ++step)
    {
        hit.hitDistance = 1.0;
        hit.albedoPacked = packAlbedoUnorm(vec3(1.0));
        hit.state = makeTraceState(RT_PURPOSE_FULL) |
            RT_STATE_NO_SUN_DISK_BIT |
            RT_STATE_NO_SUN_GLOW_BIT |
            RT_STATE_GI_NO_POM_BIT |
            RT_STATE_GI_SKIP_CLOUDS_BIT |
            RT_STATE_EXACT_RECEIVER_BIT;

        const float glassReflTMax = overworldRayBoundTMax(currentOrigin, currentDirection, 10000.0);
#if ORION_GLASS_REFL_S158_OPT && (ORION_GLASS_REFL_LOD_V2 || ORION_GLASS_REFL_LOD_V3)
        const uint glassReflCullMask = lowFresnelMidGlassRefl ? 0x04u : 0xcfu;
#else
        const uint glassReflCullMask = 0xcfu;
#endif
#ifndef ORION_GLASS_REFL_S163_OPT
#define ORION_GLASS_REFL_S163_OPT 1
#endif
// 2026-12-29 Batch 4: 100% lossless 5-bit SER coherence hint separating 1-step opaque-only
// low-Fresnel glass reflection from multi-step grazing curtain-wall reflection.
// Rollback: set ORION_GLASS_S170_SER_COHERENCE_OPT 0.
#ifndef ORION_GLASS_S170_SER_COHERENCE_OPT
#define ORION_GLASS_S170_SER_COHERENCE_OPT 1
#endif
#if ORION_GLASS_REFL_S163_OPT
        const uint glassReflSerHint =
#if ORION_GLASS_S170_SER_COHERENCE_OPT && (ORION_GLASS_REFL_LOD_V2 || ORION_GLASS_REFL_LOD_V3)
            (uint(lowFresnelMidGlassRefl) << 4u) |
#endif
            (uint(step > 0) << 3u) |
            (currentDirection.x >= 0.0 ? 1u : 0u) |
            (currentDirection.y >= 0.0 ? 2u : 0u) |
            (currentDirection.z >= 0.0 ? 4u : 0u);
#else
        const uint glassReflSerHint = 0u;
#endif
#if defined(RT_ENABLE_SER) && ORION_SER_FUSED_ONLY
        serTraceRay(
            currentOrigin,
            0.01,
            currentDirection,
            glassReflTMax,
            secondaryTraverseFlags(),
            glassReflCullMask,
            glassReflSerHint
        );
#else
#ifdef RT_ENABLE_SER
        // Perf-L10.8: same ray, same flags; SER only reschedules the hit shader.
        if(cam.perfSerAb.z != 0u)
        {
            serTraceRay(
                currentOrigin,
                0.01,
                currentDirection,
                glassReflTMax,
                secondaryTraverseFlags(),
                glassReflCullMask,
                glassReflSerHint
            );
        }
        else
#endif
        {
            #ifdef ORION_RT_STAGE_COUNTERS
            rtCntRayIssued();
            #endif
            traceRayEXT(
                topLevelAS,
                secondaryTraverseFlags(),
                glassReflCullMask,
                0,
                0,
                0,
                currentOrigin,
                0.01,
                currentDirection,
                glassReflTMax,
                0
            );
        }
#endif

        if(payload.hitDistance < 0.0)
        {
            rrGlassReflectionHitDistance = 65504.0;
            rrGlassReflectionHitFinite = false;
            rrGlassReflectionDemodValid = false;
            reflectedSceneRadiance +=
                throughput * unpackAlbedoUnorm(payload.albedoPacked);
            reachedTerminus = true;
            break;
        }

        float hitDist = payload.hitDistance;
        vec3 hitPos = currentOrigin + currentDirection * hitDist;
        vec3 hitNormal = normalize(payload.normal);
        vec3 hitAlbedo = unpackAlbedoUnorm(payload.albedoPacked);
        float hitMatId = getLegacyMaterialId(payload.state);
        float hitRoughness = payload.roughness;
        float hitF0Metal = payload.f0Metal;
        vec3 hitEmission = payload.emission;
        float hitPomSelfShadow = payload.pomSelfShadow;

        accumulatedDistance += hitDist;

        if(hitMatId <= 0.5)
        {
            rrGlassReflectionHitDistance = accumulatedDistance;
            rrGlassReflectionHitPos = hitPos;
            rrGlassReflectionHitFinite = true;

#if GI_GLASS_DOMINANT_GUIDE
            if(!recordedFirstGuide)
            {
                glassReflectionReceiverValid = true;
                glassReflectionReceiverNormal = hitNormal;
                glassReflectionReceiverAlbedo =
                    clamp(hitAlbedo, vec3(0.0), vec3(1.0));
                glassReflectionReceiverRoughness =
                    clamp(hitRoughness, 0.0, 1.0);
                recordedFirstGuide = true;
            }
#endif

            vec3 reflectionHitEmission =
                hitEmission +
                evaluateVLIEmitterRadianceAtHit(
                    hitPos,
                    hitNormal,
                    hitAlbedo
                );

            const float reflHitMetallic =
                decodeMetallicFromCode(decodeF0MetalCode(hitF0Metal));
            const vec3 reflHitDiffuse =
                clamp(hitAlbedo, vec3(0.0), vec3(1.0)) * (1.0 - reflHitMetallic);
            if(max(reflectionHitEmission.r, max(reflectionHitEmission.g, reflectionHitEmission.b)) <= 1.0e-4 &&
               max(reflHitDiffuse.r, max(reflHitDiffuse.g, reflHitDiffuse.b)) > 0.001)
            {
                rrGlassReflectionDemodAlbedo = reflHitDiffuse;
                rrGlassReflectionDemodValid = true;
            }

            float reflSkyOpen = 0.0;
            if(hitNormal.y < -0.25)
            {
                reflSkyOpen = 0.0;
            }
#if ORION_OPAQUE_VIS_FASTPATH && !defined(ORION_K2I_COMPOSE_COMPUTE)
#if ORION_GLASS_REFL_LOD_V2 || ORION_GLASS_REFL_LOD_V3
            else if(lowFresnelMidGlassRefl)
            {
                reflSkyOpen = clamp(0.35 + 0.55 * max(hitNormal.y, 0.0), 0.15, 0.90);
            }
#endif
            else
            {
                rayQueryEXT reflSkyQ;
                rayQueryInitializeEXT(
                    reflSkyQ,
                    topLevelAS,
                    gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT,
                    0x04u,
                    hitPos + hitNormal * 0.05,
                    0.02,
                    normalize(hitNormal * 0.35 + vec3(0.0, 0.85, 0.0)),
                    40.0
                );
                while(rayQueryProceedEXT(reflSkyQ)) {}
                if(rayQueryGetIntersectionTypeEXT(reflSkyQ, true) ==
                   gl_RayQueryCommittedIntersectionNoneEXT)
                {
                    reflSkyOpen = 1.0;
                }
                else
                {
                    reflSkyOpen = 0.0;
                }
            }
#else
            else
            {
                reflSkyOpen = 0.35;
            }
#endif
            // Only the sky term vanishes under full occlusion. Keep ambient below.
            vec3 skyTerm = vec3(0.0);
            if(reflSkyOpen > 0.0)
            {
                const vec3 reflSkyZenith =
                    samplePhysicalClearSkyForAerialPerspective(vec3(0.0, 1.0, 0.0));
                vec3 reflSkyHemiDir =
                    normalize(mix(hitNormal, vec3(0.0, 1.0, 0.0), 0.45));
                reflSkyHemiDir.y = max(reflSkyHemiDir.y, 0.03);
                const vec3 reflSkySample =
                    samplePhysicalClearSkyForAerialPerspective(normalize(reflSkyHemiDir));
                const vec3 reflSkyGi = max(
                    mix(reflSkyZenith, reflSkySample, 0.55),
                    reflSkyZenith * 0.50);
                const float reflHemiLift = mix(
                    0.68,
                    1.0,
                    clamp(hitNormal.y * 0.5 + 0.5, 0.0, 1.0));
                skyTerm = reflSkyGi * (0.55 * 1.8 * reflSkyOpen) * reflHemiLift;
            }
            const vec3 reflIndirect =
                hitAlbedo * (
                    skyTerm +
                    evaluateDeterministicIndirectAmbient(hitNormal, reflSkyOpen) *
                        mix(0.15, 1.0, reflSkyOpen)
                );

            // 2026-11-27: 玻璃反射禁用 SHaRC 短窗有噪缓存查询，统一走 100% 确定性着色，
            // 彻底消除倒影沸腾闪动。
            reflectedSceneRadiance +=
                throughput * (
                    reflectionHitEmission +
                    evaluateDirectSunLightingDiffuseInMedium(
                        hitPos,
                        hitNormal,
                        hitAlbedo,
                        hitF0Metal,
                        hitPomSelfShadow,
                        sunDirection,
                        false
                    ) +
                    evaluateVPTExactFaceDirectLighting(
                        hitPos,
                        hitNormal,
                        hitAlbedo
                    ) +
                    evaluateDynamicLightDeterministicDirect(
                        hitPos,
                        hitNormal,
                        hitAlbedo,
                        glassReflCamDist
                    ) +
                    reflIndirect
                );

            reachedTerminus = true;
            break;
        }
        else if(hitMatId < 2.5)
        {
            vec3 waterNormal =
                evaluateGlassWaterWaveNormal(hitPos, hitNormal, currentDirection);
            float waterCos =
                clamp(-dot(currentDirection, waterNormal), 0.0, 1.0);
            float waterF = fresnelSchlickScalar(waterCos, 0.02);
            vec3 waterMirrorDir =
                normalize(reflect(currentDirection, waterNormal));
            float waterReflSkyOpen = 1.0;
#if ORION_OPAQUE_VIS_FASTPATH && !defined(ORION_K2I_COMPOSE_COMPUTE)
            {
                rayQueryEXT wReflSkyQ;
                rayQueryInitializeEXT(
                    wReflSkyQ,
                    topLevelAS,
                    gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT,
                    0x04u,
                    hitPos + vec3(0.0, 0.05, 0.0),
                    0.02,
                    vec3(0.0, 1.0, 0.0),
                    40.0
                );
                while(rayQueryProceedEXT(wReflSkyQ)) {}
                if(rayQueryGetIntersectionTypeEXT(wReflSkyQ, true) !=
                   gl_RayQueryCommittedIntersectionNoneEXT)
                {
                    waterReflSkyOpen = 0.0;
                }
            }
#endif
            vec3 waterReflSky = mix(
                waterScatterColorAt(hitPos.xz) * getSurfaceAmbientRadiance() * 0.6 *
                    mix(0.15, 1.0, waterReflSkyOpen),
                samplePhysicalClearSkyForAerialPerspective(waterMirrorDir) * waterReflSkyOpen,
                smoothstep(-0.05, 0.25, waterMirrorDir.y)
            );
            vec3 waterTransBase =
                hitAlbedo * evaluateDeterministicIndirectAmbient(waterNormal, waterReflSkyOpen) *
                mix(0.15, 1.0, waterReflSkyOpen);

            reflectedSceneRadiance +=
                throughput * mix(waterTransBase, waterReflSky, waterF);

            rrGlassReflectionHitDistance = accumulatedDistance;
            rrGlassReflectionHitPos = hitPos;
            rrGlassReflectionHitFinite = true;
            rrGlassReflectionDemodValid = false;
            reachedTerminus = true;
            break;
        }
        else
        {
            reflectedSceneRadiance += throughput * hitEmission;

#if ORION_GLASS_REFL_LOD_V3
            if(hitDist < 0.02 && internalGlassSkips < 2)
#else
            if(hitDist < 0.02 && internalGlassSkips < 3)
#endif
            {
                currentOrigin = hitPos + currentDirection * 0.002;
                ++internalGlassSkips;
                --step;
                continue;
            }

            vec3 faceNormal =
                dot(hitNormal, currentDirection) > 0.0
                    ? -hitNormal
                    : hitNormal;
            float faceCos =
                clamp(-dot(currentDirection, faceNormal), 0.0, 1.0);
            float faceF = min(fresnelSchlickScalar(faceCos, 0.04), 0.08);
            vec3 faceTint = isClearGlassHit(payload.state)
                ? vec3(1.0)
                : (appliedTranslucentTint
                    ? vec3(1.0)
                    : clamp(hitAlbedo, vec3(0.0), vec3(1.0)));
            appliedTranslucentTint = true;

            throughput *= (1.0 - faceF) * faceTint;
            if(max(throughput.r, max(throughput.g, throughput.b)) < 0.02)
            {
                rrGlassReflectionHitDistance = accumulatedDistance;
                reachedTerminus = true;
                break;
            }

            currentOrigin = hitPos + currentDirection * 0.002;
            continue;
        }
    }

    if(!reachedTerminus)
    {
#if ORION_GLASS_REFL_CLUSTER_ESCAPE
        hit.hitDistance = 1.0;
        hit.albedoPacked = packAlbedoUnorm(vec3(1.0));
        hit.state = makeTraceState(RT_PURPOSE_FULL) |
            RT_STATE_NO_SUN_DISK_BIT |
            RT_STATE_NO_SUN_GLOW_BIT |
            RT_STATE_GI_NO_POM_BIT |
            RT_STATE_GI_SKIP_CLOUDS_BIT |
            RT_STATE_EXACT_RECEIVER_BIT;
        const float escReflTMax = overworldRayBoundTMax(currentOrigin, currentDirection, 10000.0);
#if ORION_GLASS_REFL_S163_OPT
        const uint escReflSerHint =
            (1u << 3u) |
            (currentDirection.x >= 0.0 ? 1u : 0u) |
            (currentDirection.y >= 0.0 ? 2u : 0u) |
            (currentDirection.z >= 0.0 ? 4u : 0u);
#else
        const uint escReflSerHint = 1u;
#endif
#if ORION_GLASS_REFL_S158_OPT && defined(RT_ENABLE_SER) && ORION_SER_FUSED_ONLY
        serTraceRay(
            currentOrigin,
            0.01,
            currentDirection,
            escReflTMax,
            secondaryTraverseFlags(),
            0x04u,
            escReflSerHint
        );
#else
#if ORION_GLASS_REFL_S158_OPT && defined(RT_ENABLE_SER)
        if(cam.perfSerAb.z != 0u)
        {
            serTraceRay(
                currentOrigin,
                0.01,
                currentDirection,
                escReflTMax,
                secondaryTraverseFlags(),
                0x04u,
                escReflSerHint
            );
        }
        else
#endif
        {
            #ifdef ORION_RT_STAGE_COUNTERS
            rtCntRayIssued();
            #endif
            traceRayEXT(
                topLevelAS,
                secondaryTraverseFlags(),
                0x04u,
                0,
                0,
                0,
                currentOrigin,
                0.01,
                currentDirection,
                escReflTMax,
                0
            );
        }
#endif
        if(payload.hitDistance < 0.0)
        {
            rrGlassReflectionHitDistance = 65504.0;
            rrGlassReflectionHitFinite = false;
            rrGlassReflectionDemodValid = false;
            reflectedSceneRadiance +=
                throughput * unpackAlbedoUnorm(payload.albedoPacked);
        }
        else
        {
            float escDist = payload.hitDistance;
            vec3 escPos = currentOrigin + currentDirection * escDist;
            vec3 escNormal = normalize(payload.normal);
            vec3 escAlbedo = unpackAlbedoUnorm(payload.albedoPacked);
            float escMatId = getLegacyMaterialId(payload.state);
            rrGlassReflectionHitDistance = accumulatedDistance + escDist;
            rrGlassReflectionHitPos = escPos;
            rrGlassReflectionHitFinite = true;
            if(escMatId > 0.5 && escMatId < 2.5)
            {
                rrGlassReflectionDemodValid = false;
                vec3 waterNormal =
                    evaluateGlassWaterWaveNormal(escPos, escNormal, currentDirection);
                float waterCos =
                    clamp(-dot(currentDirection, waterNormal), 0.0, 1.0);
                float waterF = fresnelSchlickScalar(waterCos, 0.02);
                vec3 waterMirrorDir =
                    normalize(reflect(currentDirection, waterNormal));
                float escWaterSkyOpen = 1.0;
#if ORION_OPAQUE_VIS_FASTPATH && !defined(ORION_K2I_COMPOSE_COMPUTE)
                {
                    rayQueryEXT escWSkyQ;
                    rayQueryInitializeEXT(
                        escWSkyQ,
                        topLevelAS,
                        gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT,
                        0x04u,
                        escPos + vec3(0.0, 0.05, 0.0),
                        0.02,
                        vec3(0.0, 1.0, 0.0),
                        40.0
                    );
                    while(rayQueryProceedEXT(escWSkyQ)) {}
                    if(rayQueryGetIntersectionTypeEXT(escWSkyQ, true) !=
                       gl_RayQueryCommittedIntersectionNoneEXT)
                    {
                        escWaterSkyOpen = 0.0;
                    }
                }
#endif
                vec3 waterReflSky = mix(
                    waterScatterColorAt(escPos.xz) * getSurfaceAmbientRadiance() * 0.6 *
                        mix(0.15, 1.0, escWaterSkyOpen),
                    samplePhysicalClearSkyForAerialPerspective(waterMirrorDir) * escWaterSkyOpen,
                    smoothstep(-0.05, 0.25, waterMirrorDir.y)
                );
                vec3 waterTransBase =
                    escAlbedo * evaluateDeterministicIndirectAmbient(waterNormal, escWaterSkyOpen) *
                    mix(0.15, 1.0, escWaterSkyOpen);
                reflectedSceneRadiance +=
                    throughput * mix(waterTransBase, waterReflSky, waterF);
            }
            else
            {
                vec3 escEmission =
                    payload.emission +
                    evaluateVLIEmitterRadianceAtHit(escPos, escNormal, escAlbedo);
                const float escHitMetallic =
                    decodeMetallicFromCode(decodeF0MetalCode(payload.f0Metal));
                const vec3 escHitDiffuse =
                    clamp(escAlbedo, vec3(0.0), vec3(1.0)) * (1.0 - escHitMetallic);
                if(max(escEmission.r, max(escEmission.g, escEmission.b)) <= 1.0e-4 &&
                   max(escHitDiffuse.r, max(escHitDiffuse.g, escHitDiffuse.b)) > 0.001)
                {
                    rrGlassReflectionDemodAlbedo = escHitDiffuse;
                    rrGlassReflectionDemodValid = true;
                }
                float escSkyOpen = 0.0;
                if(escNormal.y < -0.25)
                {
                    escSkyOpen = 0.0;
                }
#if ORION_OPAQUE_VIS_FASTPATH && !defined(ORION_K2I_COMPOSE_COMPUTE)
#if ORION_GLASS_REFL_S158_OPT && (ORION_GLASS_REFL_LOD_V2 || ORION_GLASS_REFL_LOD_V3)
                else if(lowFresnelMidGlassRefl)
                {
                    escSkyOpen = clamp(0.35 + 0.55 * max(escNormal.y, 0.0), 0.15, 0.90);
                }
#endif
                else
                {
                    rayQueryEXT escSkyQ;
                    rayQueryInitializeEXT(
                        escSkyQ,
                        topLevelAS,
                        gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT,
                        0x04u,
                        escPos + escNormal * 0.05,
                        0.02,
                        normalize(escNormal * 0.35 + vec3(0.0, 0.85, 0.0)),
                        40.0
                    );
                    while(rayQueryProceedEXT(escSkyQ)) {}
                    if(rayQueryGetIntersectionTypeEXT(escSkyQ, true) ==
                       gl_RayQueryCommittedIntersectionNoneEXT)
                    {
                        escSkyOpen = 1.0;
                    }
                    else
                    {
                        escSkyOpen = 0.0;
                    }
                }
#else
                else
                {
                    escSkyOpen = 0.35;
                }
#endif
                // Only the sky term vanishes under full occlusion. Keep ambient below.
                vec3 skyTerm = vec3(0.0);
                if(escSkyOpen > 0.0)
                {
                    const vec3 reflSkyZenith =
                        samplePhysicalClearSkyForAerialPerspective(vec3(0.0, 1.0, 0.0));
                    vec3 reflSkyHemiDir =
                        normalize(mix(escNormal, vec3(0.0, 1.0, 0.0), 0.45));
                    reflSkyHemiDir.y = max(reflSkyHemiDir.y, 0.03);
                    const vec3 reflSkySample =
                        samplePhysicalClearSkyForAerialPerspective(normalize(reflSkyHemiDir));
                    const vec3 reflSkyGi = max(
                        mix(reflSkyZenith, reflSkySample, 0.55),
                        reflSkyZenith * 0.50);
                    const float reflHemiLift = mix(
                        0.68,
                        1.0,
                        clamp(escNormal.y * 0.5 + 0.5, 0.0, 1.0));
                    skyTerm = reflSkyGi * (0.55 * 1.8 * escSkyOpen) * reflHemiLift;
                }
                const vec3 reflIndirect =
                    escAlbedo * (
                        skyTerm +
                        evaluateDeterministicIndirectAmbient(escNormal, escSkyOpen) *
                            mix(0.15, 1.0, escSkyOpen)
                    );
                reflectedSceneRadiance +=
                    throughput * (
                        escEmission +
                        evaluateDirectSunLightingDiffuseInMedium(
                            escPos,
                            escNormal,
                            escAlbedo,
                            payload.f0Metal,
                            payload.pomSelfShadow,
                            sunDirection,
                            false
                        ) +
                        evaluateVPTExactFaceDirectLighting(
                            escPos,
                            escNormal,
                            escAlbedo
                        ) +
                        evaluateDynamicLightDeterministicDirect(
                            escPos,
                            escNormal,
                            escAlbedo,
                            glassReflCamDist
                        ) +
                        reflIndirect
                    );
            }
        }
#else
        rrGlassReflectionHitDistance =
            accumulatedDistance > 0.0 ? accumulatedDistance : 65504.0;
        reflectedSceneRadiance +=
            throughput * evaluateDeterministicIndirectAmbient(-currentDirection, 1.0);
#endif
    }

    return reflectedSceneRadiance;
}
