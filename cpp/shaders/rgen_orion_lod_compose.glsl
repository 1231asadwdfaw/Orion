// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// 2026-12-25 (§141 Clean P1): 抽出自 rgen_main_body.glsl 的 Orion 内置远景 LOD (mode=16) 合成块，
// 由 K2-I-Compose (Wave 4) 与非 K1K2 兜底路径共用单一真源。
    float lodDist = orionLodLinearDistAt(pixelCoord);
    if (dhFarFinite(lodDist) && lodDist > 0.5) {
        vec3 lodCamPos = (cam.viewInverse * vec4(0.0, 0.0, 0.0, 1.0)).xyz;
        vec2 lodUv = (vec2(pixelCoord) + vec2(0.5) + frameJitter) / vec2(max(size, ivec2(1)));
        vec2 lodNdc = vec2(lodUv.x * 2.0 - 1.0, 1.0 - lodUv.y * 2.0);
        vec4 lodTarget = cam.projInverse * vec4(lodNdc, 1.0, 1.0);
        vec3 lodViewTarget = abs(lodTarget.w) > 1.0e-6 ? lodTarget.xyz / lodTarget.w : lodTarget.xyz;
        float lodViewLenSq = dot(lodViewTarget, lodViewTarget);
        vec3 lodRayDir = lodViewLenSq > 1.0e-12
            ? normalize((cam.viewInverse * vec4(lodViewTarget * inversesqrt(lodViewLenSq), 0.0)).xyz)
            : vec3(0.0, 0.0, -1.0);
        vec3 lodPos = lodCamPos + lodRayDir * lodDist;

        vec4 lodColorAo = orionLodColorAoAt(pixelCoord);
        vec4 lodNormalMat = orionLodNormalMatAt(pixelCoord);

        vec3 lodAlbedo = max(lodColorAo.rgb, vec3(0.0));
        float lodSkyAo = clamp(lodColorAo.a, 0.12, 1.0);
        vec3 lodN = orionDecodeOctNormal(lodNormalMat.rg);
        int lodMatClass = int(floor(lodNormalMat.b * 4.0 + 0.5));
        float lodAux = clamp(lodNormalMat.a, 0.0, 1.0);

        // 1) 距离渐进 1x1 方块 & 次方块微纹理细节（近中景保留建筑/地表质感，远处自然平滑）
        if (lodMatClass != 1 && lodMatClass != 4) {
            float lodDetailFade = 1.0 - smoothstep(160.0, 680.0, lodDist);
            if (lodDetailFade > 0.005) {
                vec3 blkP = floor(lodPos - lodN * 0.05);
                uint bh = uint(int(blkP.x)) * 374761393u + uint(int(blkP.y)) * 668265263u + uint(int(blkP.z)) * 2147483647u;
                bh = (bh ^ (bh >> 13u)) * 1274126177u;
                float blkRand = float((bh ^ (bh >> 16u)) & 0xFFFFu) * (1.0 / 65535.0) - 0.5;

                float subFade = 1.0 - smoothstep(110.0, 340.0, lodDist);
                vec3 subP = floor((lodPos - lodN * 0.05) * 4.0);
                uint sh = uint(int(subP.x)) * 1597334677u + uint(int(subP.y)) * 3812015801u + uint(int(subP.z)) * 2798796415u;
                sh = (sh ^ (sh >> 13u)) * 2246822519u;
                float subRand = float((sh ^ (sh >> 16u)) & 0xFFFFu) * (1.0 / 65535.0) - 0.5;

                float isWall = step(abs(lodN.y), 0.5);
                float blkAmp = (lodMatClass == 2) ? 0.13 : mix(0.06, 0.09, isWall);
                float courseBand = isWall * ((int(blkP.y) & 1) == 0 ? 0.035 : -0.035);
                float grain = blkRand * blkAmp + subRand * (0.045 * subFade) + courseBand;
                lodAlbedo *= clamp(1.0 + grain * lodDetailFade, 0.86, 1.14);
            }
        }

        // 2) 屏幕空间接触 AO（利用深度邻域压暗墙角/檐下/建筑底部；水面与 >550m 远景跳过）
        if (lodDist < 550.0 && lodMatClass != 1) {
            float d0 = orionLodLinearDistAt(pixelCoord + ivec2(2, 0));
            float d1 = orionLodLinearDistAt(pixelCoord + ivec2(-2, 0));
            float d2 = orionLodLinearDistAt(pixelCoord + ivec2(0, 2));
            float d3 = orionLodLinearDistAt(pixelCoord + ivec2(0, -2));
            float aoThresh = max(0.8, lodDist * 0.006);
            float aoMaxGap = max(12.0, lodDist * 0.06);
            float closerCount = 0.0;
            if (d0 > 0.5 && (lodDist - d0) > aoThresh && (lodDist - d0) < aoMaxGap) closerCount += 1.0;
            if (d1 > 0.5 && (lodDist - d1) > aoThresh && (lodDist - d1) < aoMaxGap) closerCount += 1.0;
            if (d2 > 0.5 && (lodDist - d2) > aoThresh && (lodDist - d2) < aoMaxGap) closerCount += 1.0;
            if (d3 > 0.5 && (lodDist - d3) > aoThresh && (lodDist - d3) < aoMaxGap) closerCount += 1.0;
            float contactWeight = closerCount * 0.25 * (1.0 - smoothstep(180.0, 550.0, lodDist));
            lodSkyAo *= mix(1.0, 0.74, contactWeight);
        }

        const bool lodIsOverworld = abs(cam.weatherParams.z - 1.0) < 0.25;
        const bool lodIsNether = abs(cam.weatherParams.z - 2.0) < 0.25;
        const bool lodIsEnd = abs(cam.weatherParams.z - 3.0) < 0.25;

        vec3 lodSunDir = normalize(getTimeDrivenSkyLightDirection());
        float lodDayFactor = smoothstep(0.02, 0.25, lodSunDir.y);
        float lodCloudTrans = (lodIsOverworld && lodSunDir.y > 0.0)
            ? c3CloudSunTransmittance(lodPos + lodSunDir * 0.001, lodSunDir)
            : 1.0;
        vec3 lodSunRadiance = lodIsNether
            ? vec3(0.0)
            : (getTimeDrivenSkyLightColor() *
               3.2 *
               getTimeDrivenSkyLightRadianceScale() *
               lodCloudTrans);

        // 3) 真实投射阴影：近场 TLAS 实体投影到 LOD + LOD 投影空间太阳射线阴影（端点一次投影、步进零矩阵乘）
        float lodSunVis = 1.0;
        float lodElevation = getTimeDrivenSunElevation();
        bool lodHorizonSun = lodIsOverworld && lodElevation >= 0.0;
        // The shared light direction changes at zero, while solar energy
        // remains selected down to -0.015. Never aim sunlight along the moon.
        if (lodIsOverworld) {
            float horizonWeight = lodElevation >= 0.0
                ? smoothstep(0.0, 0.055, lodElevation)
                : 1.0 - smoothstep(-0.035, -0.015, lodElevation);
            lodSunRadiance *= horizonWeight;
        }
        if (!lodIsNether && (lodSunDir.y > 0.015 || lodHorizonSun) && dot(lodN, lodSunDir) > 0.01) {
            if (lodDist < 220.0) {
                rayQueryEXT lodSunQuery;
                rayQueryInitializeEXT(
                    lodSunQuery,
                    topLevelAS,
                    gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT,
                    g_secondaryCullMask,
                    lodPos + lodN * 0.75 + lodSunDir * 0.45,
                    0.5,
                    lodSunDir,
                    150.0
                );
                rayQueryProceedEXT(lodSunQuery);
                if (rayQueryGetIntersectionTypeEXT(lodSunQuery, true) != gl_RayQueryCommittedIntersectionNoneEXT) {
                    lodSunVis = 0.0;
                }
            }
            if (lodSunVis > 0.01 && lodDist < 1200.0) {
                float sssJitter = fract(52.9829189 * fract(dot(
                    vec2(pixelCoord) + vec2(float(cam.frameCount & 31u) * 5.588238),
                    vec2(0.06711056, 0.00583715)
                )));
                float marchMax = clamp(lodDist * 0.28, 48.0, 180.0);
                vec3 sOrigin = lodPos + lodN * 0.55;
                vec4 sClip0 = cam.viewProj * vec4(sOrigin + lodSunDir * 1.4, 1.0);
                vec4 sClip1 = cam.viewProj * vec4(sOrigin + lodSunDir * marchMax, 1.0);
                int sSteps = (lodDist < 550.0) ? 7 : 4;
                for (int sStep = 0; sStep < sSteps; ++sStep) {
                    float frac = (float(sStep) + 0.35 + 0.65 * sssJitter) / float(sSteps);
                    float u = frac * frac;
                    vec4 sClip = mix(sClip0, sClip1, u);
                    if (sClip.w <= 0.5) {
                        break;
                    }
                    vec2 sNdc = sClip.xy / sClip.w;
                    vec2 sUv = vec2(sNdc.x * 0.5 + 0.5, 0.5 - sNdc.y * 0.5);
                    ivec2 sCoord = ivec2(sUv * vec2(size) - frameJitter);
                    if (sCoord.x < 0 || sCoord.y < 0 || sCoord.x >= size.x || sCoord.y >= size.y) {
                        break;
                    }
                    float occDist = orionLodLinearDistAt(sCoord);
                    float t = mix(1.4, marchMax, u);
                    float sDist = length((sOrigin + lodSunDir * t) - lodCamPos);
                    float sBias = max(0.9, sDist * 0.0045);
                    float sThick = max(16.0, t * 0.75 + sDist * 0.055);
                    if (occDist > 0.5 && (sDist - occDist) > sBias && (sDist - occDist) < sThick) {
                        lodSunVis = smoothstep(950.0, 1200.0, lodDist);
                        break;
                    }
                }
            }
        }

        vec3 lodSkyZenith = vec3(0.0);
        vec3 lodSkyGi = vec3(0.0);
        if (lodIsNether) {
            lodSkyGi = vec3(0.24, 0.095, 0.06);
        } else if (lodIsEnd) {
            lodSkyGi = endPlanetLight(lodN);
        } else {
            vec3 lodUpDir = normalize(mix(lodN, vec3(0.0, 1.0, 0.0), 0.70));
            lodUpDir.y = max(lodUpDir.y, 0.25);
            vec3 lodSunHemi = normalize(vec3(lodSunDir.x, max(lodSunDir.y, 0.38), lodSunDir.z));
            vec3 lodAntiHemi = normalize(vec3(-lodSunDir.x, 0.36, -lodSunDir.z));
            float sunFaceMix = smoothstep(-0.30, 0.55, dot(lodN, lodSunDir));
            lodSkyZenith = samplePhysicalClearSkyForAerialPerspective(lodUpDir);
            vec3 lodSkySunSide = samplePhysicalClearSkyForAerialPerspective(lodSunHemi);
            vec3 lodSkyAntiSide = samplePhysicalClearSkyForAerialPerspective(lodAntiHemi);
            vec3 lodHemiSide = mix(lodSkyAntiSide, lodSkySunSide, sunFaceMix);
            lodSkyGi = lodSkyZenith * 0.62 + lodHemiSide * 0.26 + lodSkyAntiSide * 0.12;
        }

        vec3 lodAmbient = lodAlbedo * getSurfaceAmbientRadiance(lodN) * mix(0.85, 1.0, lodSkyAo);
        vec3 lodViewDir = normalize(-lodRayDir);
        vec3 lodLit = vec3(0.0);
        vec3 lodGuideNormal = lodN;
        float lodGuideRoughness = 0.95;
        vec3 lodGuideSpec = vec3(0.0);
        vec3 lodGuideDiffuse = lodAlbedo;
        float lodGuideSpecHitDist = 65504.0;

        if (lodMatClass == 4) {
            // 自发光方柱（红石灯/海晶灯/灯笼/岩浆/荧石等）：线性化后对齐近场 RT 暖橙灯火色温与亮度
            vec3 lodLinEmissive = lodAlbedo * lodAlbedo;
            vec3 lodEmissiveTint = mix(vec3(1.0, 0.48, 0.14), vec3(1.0), 0.30);
            lodLit = lodLinEmissive * lodEmissiveTint * mix(5.8, 4.2, lodDayFactor) + lodAmbient;
            lodGuideRoughness = 0.85;
        } else if (lodMatClass == 1) {
            // 远景水体：与近场 RT 同源 FFT 波浪法线 + Schlick Fresnel + 投影空间山体/城市灯火反射 + 岸线 TLAS 剪影反射
            float lodWaterNoV = clamp(-lodRayDir.y, 0.0, 1.0);
            float lodHorizonFade = 1.0 - exp(-4.0 * lodWaterNoV);
            float lodProjScale = float(max(size.y, 1)) / (2.0 * max(tan(cam.cameraParams.z * 0.5), 0.05));
            float lodWaveLod = waterFftSlopeLodFromProj(lodPos, lodDist, lodProjScale);
            float lodWaveCamDist = lodDist;
            vec2 lodWaterSlope = waterNaturalWaveGradient(lodPos.xz, lodWaveCamDist, lodHorizonFade, lodWaveLod);
            vec3 waterN = normalize(vec3(-lodWaterSlope.x, 1.0, -lodWaterSlope.y));
            // OrionVoxelLodMesher stores bins 1/2/4/8/12 in a UNORM4
            // channel. Only deep bins indicate open water outside the grid.
            float depthBin = lodAux*15.0;
            float fallback = depthBin<0.5 ? 0.29 : mix(0.095,1.0,smoothstep(3.0,8.0,depthBin));
            float lodExposure = swellBiome(lodPos,fallback);
            vec2 lodCrest = lodPos.xz;
            vec2 lodShadingSlope;
            // From altitude, filter along the longer projected water-plane axis.
            // Reuse the FFT footprint and retain the shoreline view at low altitude.
            float foamPixel=exp2(lodWaveLod)*cam.waterFftParams.x/512.0;
            float swellPixel = swellFootprint(lodDist,lodProjScale,lodWaterNoV);
            swellPixel = mix(swellPixel, max(swellPixel, foamPixel),
                smoothstep(256.0, 640.0, lodDist * lodWaterNoV));
            vec4 lodSwell = surfaceSwell(lodCrest,lodViewDir,windDirXZ(),
                swellTimeSeconds(),
                swellIntensity(lodExposure),lodDist,swellPixel,lodShadingSlope);
            waterN = swellNormal(waterN,lodShadingSlope,lodExposure,lodWaveLod);
            // Match the primary interface before computing the Fresnel term,
            // ray and denoiser guide. A post-reflection clamp alone leaves
            // back-facing waves at nearly full sky reflectance.
            if(WATER_REMIX_BENT_NORMAL != 0 && lodViewDir.y > 0.0)
                waterN = waterVisibleInterface(waterN,lodViewDir);
            lodGuideNormal = waterN;

            float NdotV = max(dot(waterN, lodViewDir), 0.02);
            float f1 = 1.0 - NdotV;
            float f2 = f1 * f1;
            float fresnel = clamp(0.0200593 + (1.0 - 0.0200593) * f2 * f2 * f1, 0.0200593, 0.98);

            float waterRough = mix(0.014, 0.032, smoothstep(120.0, 1200.0, lodDist));
            // Same RR interface as the primary water hit across the handoff.
            // Keep the physical FFT normal and solar lobe independent of RR.
            float guideBlend = (cam.waterSimState.w == 0u && lodViewDir.y > 0.0)
                ? 1.0 - smoothstep(256.0, 512.0, lodDist) : 0.0;
            float guideRefr = 0.0;
            float guideRough = waterRough;
            lodGuideRoughness = waterRough;
            if (guideBlend > 0.0) {
                float grazing = 1.0 - lodWaterNoV;
                float g2 = grazing * grazing;
                float geoF = 0.02 + 0.98 * g2 * g2 * grazing;
                float guideF = geoF;
                float unresolved = 0.0;
                if (waterN.y > 0.25 && cam.waterFftParams.y > 0.0 && cam.waterFftParams2.z > 0.0) {
                    if (lodWaveLod > -1.0) {
                        vec4 moments = waterSwellMoments(lodPos.xz, lodWaveLod);
                        float gain = WATER_FFT_TOTAL_GAIN * cam.waterFftParams2.z;
                        float varSlope = max(0.0, moments.y - dot(moments.zw, moments.zw));
                        unresolved = smoothstep(-1.0, 1.0, lodWaveLod) *
                            smoothstep(0.001, 0.035, varSlope * gain * gain);
                    }
                    guideF = mix(geoF, fresnel, 0.40 * (1.0 - unresolved));
                }
                guideRefr = 1.0 - smoothstep(0.12, 0.45, guideF);
                float nearRough = WATER_SURFACE_SUN_ROUGHNESS +
                    0.105 * clamp(cam.surfacePrecipitation.x, 0.0, 1.0) +
                    0.045 * smoothstep(38.0, 145.0, lodDist);
                guideRough = mix(waterRough, nearRough, guideBlend);
                lodGuideRoughness = mix(waterRough,
                    mix(nearRough + 0.11 * unresolved, 0.34, guideRefr), guideBlend);
                lodGuideNormal = normalize(mix(waterN, vec3(0.0, 1.0, 0.0),
                    0.55 * guideRefr * guideBlend));
            }
            lodGuideSpec = rrEnvBRDFApprox2(
                vec3(mix(0.0200593, 0.02, guideBlend)), guideRough * guideRough, NdotV);
            lodGuideSpecHitDist = 10000.0; // sky only; keep actual reflection hits below

            vec3 reflDir = reflect(lodRayDir, waterN);
            reflDir.y = max(reflDir.y, 0.015);
            reflDir = normalize(reflDir);

            vec3 reflRadiance = lodIsOverworld
                ? samplePhysicalClearSkyForAerialPerspective(reflDir) * mix(0.62, 1.0, lodCloudTrans)
                : lodSkyGi;

            bool ssrHit = false;
#if ORION_FAR_VOXEL_RT_PHASE2
            // Far-Field Voxel RT (Phase 2): 远景水体直接用硬件 farLodTlas 追踪真实 3D 山体/森林/灯火倒影
            if (lodDist < 2048.0) {
                float farWReflT = -1.0;
                vec3 farWReflRad = vec3(0.0);
                if (farLodTraceRadiance(
                        lodPos + vec3(0.0, 0.35, 0.0), reflDir, lodSunDir,
                        1.5, min(lodDist * 1.2 + 512.0, 1536.0),
                        false, true,
                        farWReflT, farWReflRad))
                {
                    reflRadiance = farWReflRad;
                    lodGuideSpecHitDist = farWReflT;
                    ssrHit = true;
                }
            }
#endif
            if (!ssrHit && lodDist < 1600.0) {
                float ssrMaxDist = min(lodDist * 0.85, 650.0);
                float ssrJitter = fract(52.9829189 * fract(dot(
                    vec2(pixelCoord) + vec2(float(cam.frameCount & 31u) * 5.588238),
                    vec2(0.06711056, 0.00583715)
                )));
                vec3 rOrigin = lodPos + vec3(0.0, 0.25, 0.0);
                vec4 rClip0 = cam.viewProj * vec4(rOrigin + reflDir * 3.5, 1.0);
                vec4 rClip1 = cam.viewProj * vec4(rOrigin + reflDir * ssrMaxDist, 1.0);
                int ssrSteps = (lodDist < 550.0) ? 8 : 5;
                for (int rStep = 0; rStep < ssrSteps; ++rStep) {
                    float frac = (float(rStep) + 0.25 + 0.65 * ssrJitter) / float(ssrSteps);
                    float u = frac * frac;
                    vec4 rClip = mix(rClip0, rClip1, u);
                    if (rClip.w <= 0.5) {
                        break;
                    }
                    vec2 rNdc = rClip.xy / rClip.w;
                    vec2 rUv = vec2(rNdc.x * 0.5 + 0.5, 0.5 - rNdc.y * 0.5);
                    if (rUv.x < 0.0 || rUv.x > 1.0 || rUv.y < 0.0 || rUv.y > 1.0) {
                        break;
                    }
                    ivec2 rCoord = ivec2(rUv * vec2(size) - frameJitter);
                    if (rCoord.x < 0 || rCoord.y < 0 || rCoord.x >= size.x || rCoord.y >= size.y) {
                        break;
                    }
                    float occDist = orionLodLinearDistAt(rCoord);
                    float t = mix(3.5, ssrMaxDist, u);
                    float rDist = length((rOrigin + reflDir * t) - lodCamPos);
                    float rThick = max(14.0, t * 0.45 + rDist * 0.04);
                    if (occDist > 0.5 && occDist < rDist && (rDist - occDist) < rThick) {
                        vec4 rNrmMat = orionLodNormalMatAt(rCoord);
                        int rMat = int(floor(rNrmMat.b * 4.0 + 0.5));
                        if (rMat != 1) {
                            vec4 rColAo = orionLodColorAoAt(rCoord);
                            vec3 rAlb = max(rColAo.rgb, vec3(0.0));
                            vec3 rLit = vec3(0.0);
                            if (rMat == 4) {
                                rLit = (rAlb * rAlb) * mix(vec3(1.0, 0.48, 0.14), vec3(1.0), 0.30) * mix(5.5, 4.0, lodDayFactor);
                            } else {
                                vec3 rN = orionDecodeOctNormal(rNrmMat.rg);
                                float rNdotL = max(dot(rN, lodSunDir), 0.0);
                                rLit = rAlb * (
                                    lodSunRadiance * sunDiffuseStrength() * rNdotL * 0.318309886 +
                                    lodSkyGi * mix(0.65, 1.0, rColAo.a) * 1.4 +
                                    getSurfaceAmbientRadiance()
                                );
                                if (rNrmMat.a > 0.20) {
                                    float rCity = pow(rNrmMat.a, 2.8);
                                    rLit += vec3(1.0, 0.38, 0.08) * (rCity * mix(1.4, 0.25, lodDayFactor));
                                }
                            }
                            if (lodIsOverworld && cam.waterSimState.w == 0u) {
                                rLit = applyClearSkyAerialPerspective(rLit, lodCamPos, reflDir, occDist);
                            }
                            float edgeFade = clamp(
                                min(min(rUv.x, 1.0 - rUv.x), min(rUv.y, 1.0 - rUv.y)) * 8.0,
                                0.0, 1.0
                            );
                            reflRadiance = mix(reflRadiance, rLit, edgeFade);
                            lodGuideSpecHitDist = t;
                            ssrHit = true;
                            break;
                        }
                    }
                }
            }

            if (!ssrHit && lodDist < 200.0) {
                rayQueryEXT lodReflQuery;
                rayQueryInitializeEXT(
                    lodReflQuery,
                    topLevelAS,
                    gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT,
                    g_secondaryCullMask,
                    lodPos + vec3(0.0, 0.25, 0.0) + reflDir * 0.5,
                    0.5,
                    reflDir,
                    96.0
                );
                rayQueryProceedEXT(lodReflQuery);
                if (rayQueryGetIntersectionTypeEXT(lodReflQuery, true) != gl_RayQueryCommittedIntersectionNoneEXT) {
                    vec3 shoreRefl = lodSkyGi * 0.28 + getSurfaceAmbientRadiance() * 0.18;
                    reflRadiance = mix(reflRadiance, shoreRefl, 0.78);
                    lodGuideSpecHitDist = rayQueryGetIntersectionTEXT(lodReflQuery, true);
                }
            }

            float waterNdotL = max(dot(waterN, lodSunDir), 0.0);
#if WATER_SURFACE_SUN_GLINT
            BsdfTerms waterBsdf = evalBSDFTerms(
                waterN, lodViewDir, lodSunDir, vec3(0.0200593), 0.0, waterRough, NdotV, false,
                -1
            );
            vec3 waterSpec = waterBsdf.specular * waterNdotL * lodSunRadiance * lodSunVis;
#else
            vec3 waterSpec = vec3(0.0);
#endif

            // OrionVoxelLodMesher stores depth classes 1/2/4/8/12.
            // Class zero has no depth measurement. Use regional exposure.
            float waterDepthBlocks = depthBin<0.5 ? mix(2.0,24.0,smoothstep(0.2,0.8,lodExposure))
                : depthBin<1.5 ? 1.5 : depthBin<3.0 ? 4.0 : depthBin<6.0 ? 7.5
                : depthBin<10.0 ? 14.0 : 26.0;
            vec3 lodWaterTint = waterBiomeTintAt(lodPos.xz);
            vec3 lodAbsorption = waterAbsorptionColorForTint(lodWaterTint);
            vec3 waterTrans = exp(-waterDepthBlocks * lodAbsorption);
            vec3 waterScatterCol = waterScatterColorForTint(lodWaterTint);
            vec3 waterBedAlbedo = vec3(0.32, 0.30, 0.25);
            vec3 waterBodyColor = mix(waterScatterCol, waterBedAlbedo * 0.72, waterTrans);
            vec3 waterUnder = waterBodyColor * (
                lodSunRadiance * sunDiffuseStrength() * waterNdotL * 0.32 * lodSunVis +
                (lodIsOverworld ? lodSkyZenith * 0.65 : lodSkyGi) +
                getSurfaceAmbientRadiance()
            );
            // Match the near-field extinction and in-scattering in deep
            // water. Keep the bed contribution on shallow shelves.
            if(lodIsOverworld && cam.waterSimState.w==0u && waterDepthBlocks>2.0)
            {
                vec3 columnDir=refract(lodRayDir,waterN,1.0/1.33);
                float path=min(64.0,waterDepthBlocks/max(-columnDir.y,0.15));
                vec3 column=deepColumnLight(lodAbsorption,waterScatterCol,columnDir,path,
                    vec3(lodSunVis*lodCloudTrans),lodSunVis,lodSkyZenith);
                waterUnder=mix(waterUnder,column,smoothstep(2.0,14.0,waterDepthBlocks));
            }
            if(lodIsOverworld && cam.waterSimState.w==0u && lodExposure>0.35 && lodSwell.x>0.0)
            {
                vec3 lip = oceanCrestScatter(lodSwell,lodViewDir,lodSunDir,getTimeDrivenSunElevation(),
                    lodAbsorption,waterScatterCol*waterScatteringAmount(),cam.waterSssParams,cam.waterParams.x);
                // lodSunRadiance includes cloud attenuation and a terrain gain of 3.2.
                waterUnder += lip*(lodSunRadiance/3.2)*lodSunVis*
                    smoothstep(0.35,0.88,lodExposure)*smoothstep(0.0,0.22,lodSwell.x);
            }
            lodGuideDiffuse = mix(waterBodyColor * (1.0 - fresnel),
                max(waterScatterCol, vec3(0.04)) * guideRefr, guideBlend);
            lodLit = mix(waterUnder, reflRadiance, fresnel) + waterSpec;
            vec2 lodFoam = visibleBreaker(lodSwell,lodCrest,lodWaveLod,lodDist);
            float shoaling = 1.0 - smoothstep(1.0,4.0,waterDepthBlocks);
            float meanBreak = smoothstep(0.76,1.55,swellIntensity(lodExposure)) *
                              smoothstep(0.36,0.92,cam.waterFftParams.z/3.0)*0.006;
            float resolvedFoam=swellLace(lodCrest,lodPos.xz,windDirXZ(),swellTimeSeconds(),
                                         foamPixel,lodSwell,lodFoam.x,0.0);
            float tuft=crestTuft(lodCrest,lodSwell,swellTimeSeconds(),
                swellPixel,swellSpacing(),
                windDirXZ(),swellIntensity(lodExposure));
            float coverage = mix(max(resolvedFoam,tuft),meanBreak,smoothstep(256.0,1024.0,lodDist));
            coverage = clamp(coverage*(1.0+0.45*shoaling)*cam.waterWaveShapeParams.y,0.0,1.0);
            vec3 foamSun = (lodSunRadiance/3.2)*max(lodSunDir.y,0.0)*lodSunVis;
            vec3 foamLight = waterFoamLight(lodLit,foamSun,0.0)+0.035*lodLit;
            lodLit = mix(lodLit,foamLight,coverage);
            lodGuideDiffuse = mix(lodGuideDiffuse,vec3(0.95),coverage);
        } else {
            // 地形 / 植被 / 冰雪 / 玻璃幕墙与建筑立面
            float roughness = (lodMatClass == 3) ? 0.35 : ((lodMatClass == 2) ? 0.92 : 0.96);
            lodGuideRoughness = roughness;
            vec3 f0 = (lodMatClass == 3) ? vec3(0.05) : vec3(0.04);
            lodGuideSpec = (lodMatClass == 3) ? vec3(0.04) : vec3(0.0);

            float rawNdotL = dot(lodN, lodSunDir);
            float lodNdotL = max(rawNdotL, 0.0);
            float lodDirectAo = mix(0.82, 1.0, lodSkyAo);
            float viewNdotL = max(dot(lodN, lodViewDir), 1.0e-4);

            BsdfTerms lodBsdf = evalBSDFTerms(
                lodN, lodViewDir, lodSunDir, f0, 0.0, roughness, viewNdotL, false,
                -1
            );
            vec3 lodDiffuseBrdf = lodBsdf.kD * lodAlbedo * evaluateBurleyDiffuseAngular(
                lodN, lodViewDir, lodSunDir, roughness
            );
#if GI_OREN_NAYAR_RETRO
            if (lodNdotL > 0.0) {
                float onSigma2 = roughness * roughness;
                float onB = 0.45 * onSigma2 / (onSigma2 + 0.09);
                if (onB > 1.0e-4) {
                    vec3 onV = normalize(lodViewDir - lodN * viewNdotL);
                    vec3 onL = normalize(lodSunDir - lodN * lodNdotL);
                    float onRetro = clamp(dot(onV, onL), 0.0, 1.0);
                    lodDiffuseBrdf += lodBsdf.kD * lodAlbedo * (onB * onRetro * lodNdotL * 0.35);
                }
            }
#endif
            vec3 lodDirect = lodSunRadiance * lodSunVis * lodDirectAo * (
                lodDiffuseBrdf * sunDiffuseStrength() + lodBsdf.specular * lodNdotL
            );
            if (lodMatClass == 2) {
                lodDirect += lodSunRadiance * lodSunVis * (0.16 * lodSkyAo) * lodAlbedo * max(-rawNdotL, 0.0);
            }
            float hemiLift = mix(0.42, 1.0, clamp(lodN.y, 0.0, 1.0));
            float lodGiScale = lodIsOverworld ? 1.8 : 1.0;
            vec3 lodIndirect = lodAlbedo * (vec3(1.0) - f0) * lodSkyGi * lodGiScale * mix(0.65, 1.0, lodSkyAo) * hemiLift;
            lodLit = lodDirect + lodIndirect + lodAmbient;
            if (lodAux > 0.05) {
                float cityLight = pow(lodAux, 2.8);
                vec3 warmCity = vec3(1.0, 0.38, 0.08);
                vec3 lodLinAlb = lodAlbedo * lodAlbedo;
                float nightBoost = mix(1.0, 0.18, lodDayFactor);
                float wallWeight = mix(1.0, 0.20, smoothstep(0.35, 0.75, abs(lodN.y)));
                if (lodMatClass == 3) {
                    // 玻璃幕墙/采光窗：对齐近景 RT 暖橙窗灯亮度，并加入轻微逐窗随机变化
                    vec3 gWinId = floor(lodPos * 0.5);
                    float gWinVar = mix(0.65, 1.15, fract(sin(dot(gWinId, vec3(12.9898, 78.233, 37.719))) * 43758.5453));
                    lodLit += mix(lodLinAlb, warmCity, 0.72) * (cityLight * 2.3 * gWinVar * nightBoost);
                } else {
                    // 建筑外墙/路面暖光漫反射（屋顶按 wallWeight=0.20 大幅压暗，对齐近场暗屋顶层次）
                    lodLit += lodLinAlb * warmCity * (cityLight * 0.55 * wallWeight * nightBoost);
                    // L2-L4 远景高楼立面（仅当真实 BlockLight > 0.22 且为垂直立面时）：稀疏暖橙窗格
                    float farWinFade = smoothstep(140.0, 260.0, lodDist);
                    if (farWinFade > 0.01 && abs(lodN.y) < 0.5 && lodAux > 0.22) {
                        float wyGrid = step(0.35, fract(lodPos.y * 0.25));
                        float wxGrid = step(0.32, fract((lodPos.x + lodPos.z) * 0.25));
                        float winCell = wyGrid * wxGrid;
                        vec3 winId = floor(vec3(lodPos.x + lodPos.z, lodPos.y, lodPos.x - lodPos.z) * 0.25);
                        float winRand = fract(sin(dot(winId, vec3(12.9898, 78.233, 37.719))) * 43758.5453);
                        float winOn = step(0.55, winRand) * winCell;
                        lodLit += warmCity * (winOn * cityLight * 2.1 * farWinFade * nightBoost);
                    }
                }
            }
        }

        if (lodIsOverworld && cam.waterSimState.w == 0u) {
            float lodAtmosphereT;
            lodLit = applyClearSkyAerialPerspective(lodLit, lodCamPos, lodRayDir, lodDist, lodAtmosphereT);
            if (auditCloudLod(pixelCoord)) {
                uint band = lodDist < 512.0 ? 0u : lodDist < 2048.0 ? 1u : lodDist < 8192.0 ? 2u : 3u;
                auditCloudAdd(8u + 2u*band, 1u);
                auditCloudAdd(9u + 2u*band, uint(round(clamp(lodAtmosphereT, 0.0, 1.0)*4096.0)));
            }
        } else if (lodIsNether) {
            lodLit = mix(lodLit, vec3(0.14, 0.035, 0.02), 1.0 - exp(-lodDist * 0.0022));
        }
        currentColor = lodLit;
        dhFarFieldOursDistance = lodDist;
        orionLodComposedThisPixel = true;

#if !GI_HALFRES && !SHARC_UPDATE
        vec4 lodCurClip = cam.viewProj * vec4(lodPos, 1.0);
        if (abs(lodCurClip.w) > 1.0e-4) {
            float lodRawDepth = clamp(lodCurClip.z / lodCurClip.w, 2.0e-5, 1.0);
            imageStore(depthImage, pixelCoord, vec4(lodRawDepth, 0.0, 0.0, 0.0));
        }

        if (cam.perfAblationStage.z != 0u) {
            vec4 lodPrevClip = cam.prevViewProj * vec4(lodPos, 1.0);
            if (abs(lodCurClip.w) > 1.0e-4 && abs(lodPrevClip.w) > 1.0e-4) {
                vec2 lodPrevNdc = lodPrevClip.xy / lodPrevClip.w;
                vec2 lodCurNdc = lodCurClip.xy / lodCurClip.w;
                vec2 lodMotion = (lodPrevNdc - lodCurNdc) * vec2(0.5, -0.5);
                if (dhFarFinite(lodMotion.x) && dhFarFinite(lodMotion.y)) {
                    imageStore(dlssMotionImage, pixelCoord, vec4(lodMotion, 0.0, 1.0));
                    rtDebugPrimaryMotion = lodMotion;
                }
            }
        }

        if (!perfL10DisableG2bLocalGuide()) {
#if GI_RR_DELTA_FLAG
            imageStore(rrDiffuseAlbedoImage, pixelCoord, vec4(lodGuideDiffuse, rrDeltaCrossedFlag));
#else
            imageStore(rrDiffuseAlbedoImage, pixelCoord, vec4(lodGuideDiffuse, 1.0));
#endif
            imageStore(rrSpecularAlbedoImage, pixelCoord, vec4(lodGuideSpec, 1.0));
            imageStore(rrNormalRoughnessImage, pixelCoord, vec4(lodGuideNormal, lodGuideRoughness));
            imageStore(rrSpecularHitDistanceImage, pixelCoord, vec4(lodGuideSpecHitDist, 0.0, 0.0, 0.0));
        }
#endif
    }
