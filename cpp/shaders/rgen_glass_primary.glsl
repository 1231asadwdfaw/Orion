// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0

// Forward declaration only: the definition (11906) sits below
// tracePrimaryGenericTransparentRadiance, which now calls it for glass
// receivers as well.  `startInsideWater` is a parameter rather than a
// hard-coded true so a receiver reached through a pane in AIR does not run its
// bounce through Beer-Lambert water absorption.  Both the parameter and the
// call it enables are guarded by GI_GLASS_RECEIVER_INDIRECT, so switching the
// feature off reproduces the previous shader exactly.
// 2026-11-27: 玻璃链已改为 100% 确定性零噪点着色，不再依赖随机 GI walker。

// One straight continuation for exact clear/stained glass.  The dedicated
// Any-Hit path skips later glass faces, so this trace reaches either the
// real opaque receiver, water transport, or the sky.  Glass never owns a
// refractive or POM branch.
//
// Dead code: no call sites remain after the Orion thin-sheet port moved
// the primary camera pane to tracePrimaryGenericTransparentRadiance.  Kept
// under #if 0 for future reference (it used the pre-port pure-multiplicative
// blockTransmission * receiverRadiance model).
#if 0
vec3 tracePrimarySimpleGlassRadiance(
    vec3 glassSurfacePosition,
    vec3 rayDirection,
    vec3 glassTint,
    float glassAlpha,
    vec3 sunDirection,
    out WaterTransmissionInfo transmissionInfo
)
{
    transmissionInfo.waterPathLength = 0.0;
    transmissionInfo.receiverWorldPos = vec3(0.0);
    transmissionInfo.receiverNormal = vec3(0.0, 1.0, 0.0);
    transmissionInfo.receiverViewDirection = vec3(0.0, 0.0, 1.0);
    transmissionInfo.receiverAlbedo = vec3(0.0);
    transmissionInfo.receiverRoughness = 1.0;
    transmissionInfo.receiverF0Metal = 0.0;
    transmissionInfo.reachedUnderwaterReceiver = 0.0;
    transmissionInfo.waterSunVisibility = 1.0;
    transmissionInfo.receiverSelfEmissionRadiance = vec3(0.0);
    transmissionInfo.cameraWaterColumnTransmittance = vec3(-1.0);
    transmissionInfo.receiverSunTransmittance = vec3(0.0);
    transmissionInfo.receiverSunTransmittanceValid = 0.0;

    vec3 straightDirection = normalize(rayDirection);
    vec3 blockTransmission =
        computeGlassBlockTransmission(glassTint, glassAlpha, 0);

    hit.hitDistance = 1.0;
    hit.state = makeTraceState(RT_PURPOSE_PASSTHROUGH);

#if defined(RT_ENABLE_SER) && ORION_SER_FUSED_ONLY
    serTraceRay(
        glassSurfacePosition + straightDirection * 0.01,
        0.01,
        straightDirection,
        10000.0,
        secondaryTraverseFlags(),
        0xcfu,
        0u
    );
#else
#ifdef RT_ENABLE_SER
    // Perf-L10.8: same ray, same flags; SER only reschedules the hit shader.
    if(cam.perfSerAb.z != 0u)
    {
        serTraceRay(
            glassSurfacePosition + straightDirection * 0.01,
            0.01,
            straightDirection,
            10000.0,
            secondaryTraverseFlags(),
            0xcfu,
            0u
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
            0xcfu,
            0,
            0,
            0,
            glassSurfacePosition + straightDirection * 0.01,
            0.01,
            straightDirection,
            10000.0,
            0
        );
    }
#endif

    if(payload.hitDistance < 0.0)
    {
        return blockTransmission * unpackAlbedoUnorm(payload.albedoPacked);
    }

    vec3 hitPos =
        glassSurfacePosition +
        straightDirection * (payload.hitDistance + 0.01);
    float hitMaterialId = getLegacyMaterialId(payload.state);

    // A glass ray can enter real water.  Transfer to the authoritative water
    // walker instead of returning the water atlas colour.
    if(hitMaterialId > 0.5 && hitMaterialId < 2.5)
    {
        bool exitingWater = hitMaterialId > 1.5;
        vec3 refractedDirection = refract(
            straightDirection,
            payload.normal,
            exitingWater ? 1.33 : (1.0 / 1.33)
        );
        bool totalInternalReflection =
            dot(refractedDirection, refractedDirection) < 1.0e-6;
        if(totalInternalReflection)
        {
            refractedDirection = reflect(
                straightDirection,
                payload.normal
            );
        }

        WaterTransmissionInfo waterInfo;
        vec3 waterRadiance = tracePrimaryTransparentRadiance(
            hitPos + refractedDirection * 0.001,
            refractedDirection,
            totalInternalReflection ? exitingWater : !exitingWater,
            sunDirection,
            false,
            0.0,
            waterInfo
        );
        transmissionInfo = waterInfo;
        return blockTransmission * waterRadiance;
    }

    // Any-Hit normally removes a second glass face.  If it is still reported,
    // continue past it through the existing straight transparent walker;
    // returning the face albedo here discarded a nearby emitter/receiver.
    if(hitMaterialId >= 2.5)
    {
        WaterTransmissionInfo continuationInfo;
        vec3 continuedRadiance = tracePrimaryTransparentRadiance(
            hitPos + straightDirection * 0.001,
            straightDirection,
            false,
            sunDirection,
            false,
            0.0,
            continuationInfo
        );
        transmissionInfo = continuationInfo;
        return blockTransmission * continuedRadiance;
    }

    vec3 hitNormal = payload.normal;
    vec3 hitAlbedo = unpackAlbedoUnorm(payload.albedoPacked);
    transmissionInfo.receiverWorldPos = hitPos;
    transmissionInfo.receiverNormal = hitNormal;
    transmissionInfo.receiverViewDirection = -straightDirection;
    transmissionInfo.receiverAlbedo = hitAlbedo;
    transmissionInfo.receiverRoughness = payload.roughness;
    transmissionInfo.receiverF0Metal = payload.f0Metal;
    transmissionInfo.reachedUnderwaterReceiver = 1.0;
    transmissionInfo.waterSunVisibility = 1.0;
    // 玻璃后的接收器不喂水体多散射项（该字段只在水体走查的接收器分支导出）。
    transmissionInfo.receiverSelfEmissionRadiance = vec3(0.0);

    vec3 receiverRadiance = evaluateOpaqueSurfaceRadiance(
        hitPos,
        hitNormal,
        -straightDirection,
        hitAlbedo,
        payload.roughness,
        payload.f0Metal,
        payload.emission +
            evaluateVLIEmitterRadianceAtHit(hitPos, hitNormal, hitAlbedo),
        payload.pomSelfShadow,
        sunDirection
    );

    return blockTransmission * receiverRadiance;
}
#endif

// =====================================================
// 2026-10-07 修"玻璃反射里的天空色半圆"
//
// 旧判据（见下方 13405 起的注释）是"反射方向朝上 ⇒ 大概率天空"，据此在低 Fresnel
// 区直接采样天空 LUT、**完全不做遮挡检测**。但**朝上 != 天空**：天花板、屋檐、
// 树冠、山脊都在地平线以上。于是
//     { 低 Fresnel 区（NdotV ≳ 0.63，平面上是一个圆） }
//   ∩ { mirrorDir.y > 0.05（一个半平面） }
// 的交集 = 玻璃面上一个**天光色半圆** —— 用户报告的形状正是这个交集的几何。
//
// 现在把"朝上"换成一条**真正的可见性探针**：只问"有没有命中"（RT_PURPOSE_CLASSIFY
// 不取 albedo、不评估材质、不进 PBR），这段距离内确实没有任何几何体，才敢用解析
// 天空；否则退回真实镜面 trace（那才是正确内容）。
//   · 探针只证明 "maxDistance 格内无遮挡"，因此比旧判据严格得多；
//   · 代价 = 候选像素多一条分类射线。比对"所有候选都打完整镜面 trace"便宜，因为
//     后者命中后还要跑 evaluateOpaqueSurfaceRadiance 一整套着色。
//   · 回旧档：-DGI_GLASS_ANALYTIC_REFLECTION_PROBE=0（会有半圆）。
//
// 起点偏置 / ray flags / SBT 偏移逐字照抄 traceSunTransmittanceThroughWater 的
// 分类段，miss 约定也一致：rmiss 把
// payload.hitDistance 置负。
// =====================================================
#if !VPT_GLASS_DIELECTRIC_REWRITE
bool glassMirrorPathIsClear(
    vec3 origin,
    vec3 dir,
    float maxDistance
)
{
    hit.hitDistance = 1.0;
    hit.state = makeTraceState(RT_PURPOSE_CLASSIFY);
    #ifdef ORION_RT_STAGE_COUNTERS
    rtCntRayIssued();
    #endif
    traceRayEXT(
        topLevelAS,
        gl_RayFlagsNoneEXT,
        0xcfu,
        0,
        0,
        0,
        origin,
        0.02,
        dir,
        maxDistance,
        0
    );
    // 无命中 ⇒ 这段距离内确实没有东西挡在反射方向上。
    return payload.hitDistance < 0.0;
}
#endif

// ============================================================================
// 2026-10-26：半透明 alpha blend 拆 pass 的总闸（docs §7.4 步骤 3）
//
// 1 = 玻璃分支只**写旁路图**并把**未合成**的背景辐射返回给 rtOutput，
//     由 glass_alpha_blend.comp + glass_alpha_finish.comp 在屏幕空间合成。
// 0 = 逐位回到本轮之前的"rgen 就地合成"（下面 transmittedRadiance 那条路）。
//
// A/B 口径（两条必须同时满足才生效）：
//   · VPT_GLASS_ALPHA_BLEND=1（alpha blend 口径本身）
//   · VPT_GLASS_ALPHA_BLEND_SURFACE_RADIANCE=1（加性合成，第三轮的口径）
// 只把本宏置 0 时，宿主仍会清 74 号图 ⇒ 新 pass 找不到半透明像素、整条链惰性，
// 画面 = 旧档逐位不变。这就是 M1/M2 的回退开关。
//
// ⚠ PANE_SPECULAR=1 时强制关掉本宏：那一档要叠裸 Fresnel 反射 + 太阳 GGX 高光，
//   而那两条都在本函数**后半段**（镜面 trace + 解析天空）求和；提前返回会静默
//   丢掉它们。alpha blend 口径（Remix）本来就没有反射项，所以默认档不受影响。
// ============================================================================
// 2026-10-26（第四轮）：定义已上提到 glass_chain_common.glsl —— 两个 rahit
// 也要看到同一个值（选层语义改在 any-hit 里）。见那里的长注释。

#if VPT_GLASS_ALPHA_BLEND && VPT_GLASS_ALPHA_BLEND_DEFERRED_COMPOSITE
// 三张旁路图的唯一写点。参数语义与消费方（glass_alpha_blend.comp）逐项对应：
//   surfaceWeight      = 73.rgb（已乘本层 a 与该层之前的累积透射）
//   layerAlpha         = 73.a  = a_0
//   chainTransmittance = 74.rgb = PI(1-a_i)（第 2..N 层，any-hit 累乘）
//   paneHitT           = 74.a  （邻居搜索的共面/深度判据）
//   surfaceLight       = 75.rgb = E_bg
void storeGlassAlphaBlendDeferred(
    vec3 surfaceWeight,
    float layerAlpha,
    vec3 chainTransmittance,
    float paneHitT,
    vec3 surfaceLight)
{
    const ivec2 alphaBlendPixel =
        ivec2(gl_LaunchIDEXT.xy);

    imageStore(
        glassAlphaBlendGbufferImage,
        alphaBlendPixel,
        vec4(
            max(surfaceWeight, vec3(0.0)),
            clamp(layerAlpha, 0.0, 1.0)));

    imageStore(
        glassAlphaBlendMetaImage,
        alphaBlendPixel,
        vec4(
            clamp(chainTransmittance, vec3(0.0), vec3(1.0)),
            max(paneHitT, 1.0e-3)));

    imageStore(
        glassAlphaBlendLightImage,
        alphaBlendPixel,
        vec4(max(surfaceLight, vec3(0.0)), 1.0));
}
#endif

// ============================================================================
// 半透明重写（2026-11-02）：电介质界面 + 介质内传播
//
// 参考实现（用户提供）：Caustica-rewrite
//   · docs/GLASS_COVERAGE_20260914.md
//       "Glass blocks and panes use opaque coverage, OpenPBR transmission weight 1,
//        and an interior dielectric volume. ... Base texture alpha neither removes
//        surface samples nor scales transmission."
//   · packages/renderer-raytracing/src/main/resources/caustica/shaders/world/
//     trace_transport.slang:68-107（traceFresnel / traceLobes）
//       精确电介质 Fresnel；折射 refract(dir, N, etaI/etaT)；
//       透射权重 (1-F) * transmission_color * (etaI/etaT)^2；
//       跨界面时把路径的介质状态换成命中体的 IOR。
//   · packages/renderer-raytracing/src/main/resources/caustica/shaders/world/
//     surface_bsdf.slang:113-175
//       boundaryWeight = dielectricWeight * transmission_weight；厚壁介质的
//       Fresnel 与折射归体积输运所有，表面闭包只保留其余部分。
//
// 与旧实现（alpha blend 旁路合成 + 玻璃链 any-hit 累进 + 剖面不透明度）的差别：
//   1. 贴图 alpha 只当覆盖率，不再参与任何"透明度/混合"；a = 0.4 一类常量消失。
//   2. 反射与透射按精确 Fresnel 分配，两瓣都确定性求值（不抽签、无方差）。
//   3. 透射是真的穿过介质：进入面折射 -> 介质内走到对面 -> 出射面折射，
//      逐界面乘 (1-F)、染色与 eta^2。玻璃体积本身不带吸收（参考实现的体积只有 IOR）。
//   4. 73/74/75 三张旁路图不再被写（74.y 恒 0 => glass_alpha_finish.comp 空转），
//      玻璃链 any-hit 分支也不再被这条射线触发。资源保留，仅用于 A/B 回退。
//
// 回退：-DVPT_GLASS_DIELECTRIC_REWRITE=0 => 逐位回到本轮之前的 alpha blend 链路。
// ============================================================================
#ifndef VPT_GLASS_DIELECTRIC_REWRITE
#define VPT_GLASS_DIELECTRIC_REWRITE 1
#endif
#ifndef ORION_GLASS_REMIX_PSTR_GUIDES
#define ORION_GLASS_REMIX_PSTR_GUIDES 1
#endif
#ifndef ORION_GLASS_TWO_INTERFACE_REFRACT
#define ORION_GLASS_TWO_INTERFACE_REFRACT 1
#endif
#ifndef ORION_GLASS_RADIANCE_DOMINANCE_FIX
#define ORION_GLASS_RADIANCE_DOMINANCE_FIX 1
#endif
#ifndef ORION_GLASS_PANE_EXIT_FIX
#define ORION_GLASS_PANE_EXIT_FIX 1
#endif
#ifndef ORION_GLASS_FRESNEL_DOMINANCE
#define ORION_GLASS_FRESNEL_DOMINANCE 1
#endif
#ifndef ORION_GLASS_FAR_NOISE_FIX
#define ORION_GLASS_FAR_NOISE_FIX 1
#endif
#ifndef ORION_GLASS_LOCAL_RIS_SAMPLES
#define ORION_GLASS_LOCAL_RIS_SAMPLES 1
#endif
#ifndef VPT_GLASS_MAX_INTERFACES
// 一条视线最多跨过几个玻璃界面。1 块玻璃 = 2 个界面（进入 + 离开），
// 16 允许"眼睛 -> 多层堆叠玻璃建筑 -> 接收面"的叠放。
#define VPT_GLASS_MAX_INTERFACES 16
#endif
#ifndef ORION_GLASS_CAUSTICA_VOLUME
#define ORION_GLASS_CAUSTICA_VOLUME 1
#endif
#ifndef ORION_GLASS_CLUSTER_BLACK_FIX
#define ORION_GLASS_CLUSTER_BLACK_FIX 1
#endif
#ifndef ORION_GLASS_RECEIVER_SKY_GI
#define ORION_GLASS_RECEIVER_SKY_GI 1
#endif
#ifndef VPT_GLASS_BOUNDARY_TINT_EACH_FACE
// 染色乘几次。一条视线穿过一块玻璃会跨 **2 个界面**（进入 + 离开）。
//   0 = 只在进入界面乘一次 ⇒ 等效"一片玻璃一层色"（**当前默认**）。
//   1 = 逐界面各乘一次 ⇒ 等效 tint^2，与参考实现（Caustica）逐字一致，
//       但实测偏暗：染色玻璃红 (0.94,0.24,0.24) 平方后次通道只剩 1/4。
// 想回到参考实现原样：-DVPT_GLASS_BOUNDARY_TINT_EACH_FACE=1。
#define VPT_GLASS_BOUNDARY_TINT_EACH_FACE 0
#endif
#ifndef GI_ROUGH_TRANSMISSION
// 磨砂（致密体透射方向的锥形抖动）总闸，与旧档同名同值；旧档的 #ifndef 不会重定义。
#define GI_ROUGH_TRANSMISSION 1
#endif
#ifndef GI_ROUGH_TRANSMISSION_MAX_ANGLE
// 满粗糙度的锥半角（弧度，约 20 度）。
#define GI_ROUGH_TRANSMISSION_MAX_ANGLE 0.35
#endif

// 精确的非偏振电介质 Fresnel（逐字口径见参考 trace_transport.slang:68-75）。
// 与旧档的 Schlick(F0 = 0.04) 的关键差别：掠射角 100% 反射由公式自然给出，
// 不再依赖一个手调的 F0；全内反射由 sinT2 >= 1 判定。
float glassDielectricFresnel(float cosThetaI, float etaI, float etaT)
{
    const float eta = etaI / max(etaT, 1.0e-6);
    const float sinT2 = eta * eta * max(0.0, 1.0 - cosThetaI * cosThetaI);
    if(sinT2 >= 1.0)
    {
        return 1.0;
    }
    const float cosT = sqrt(max(0.0, 1.0 - sinT2));
    const float rs =
        (etaI * cosThetaI - etaT * cosT) /
        max(etaI * cosThetaI + etaT * cosT, 1.0e-6);
    const float rp =
        (etaT * cosThetaI - etaI * cosT) /
        max(etaT * cosThetaI + etaI * cosT, 1.0e-6);
    return clamp(0.5 * (rs * rs + rp * rp), 0.0, 1.0);
}

// Camera-path media, independent of the reflection and GI walkers.
// The transport switch restores the original face-filter model for A/B.
#ifndef ORION_GLASS_MEDIUM_TRANSPORT
// 0: validated sheet model, 1: volume model, 2: compile-only volume probe, 3: profile diagnostic.
#define ORION_GLASS_MEDIUM_TRANSPORT 0
#endif
#ifndef ORION_GLASS_MEDIUM_CONTACT
#define ORION_GLASS_MEDIUM_CONTACT 0
#endif
#ifndef VPT_GLASS_VOLUMETRIC_SSS
#define VPT_GLASS_VOLUMETRIC_SSS 1
#endif
#ifndef VPT_GLASS_REAL_TRAVERSAL
// 2026-11-13（用户："换个折射模型，看看 caustica 为什么不会漏"）：
// 对齐参考实现 trace_transport.slang:39-55 traceAdvance —— **不做任何位移**，
// 续射起点 = 真实命中点 + ε 偏移；折射只改方向。质量差异的根源：
//   位移模型把起点推过玻璃板后 0.15 格（掠射时斜向可达 0.2 格）⇒ 起点可能
//   落进相邻实体 / 越过薄结构 ⇒ 漏天空、亮缝；
//   真实遍历里进/出两个界面都是真实几何命中 ⇒ 射线物理上不可能跳过中间
//   结构 ⇒ 漏光在**结构上**不存在（参考实现不会漏就是因为这一点）。
// 代价：一块玻璃板 = 2 个界面（进+出），界面预算与染色只付一次的规则见下。
// 1 = 真实遍历（默认）/ 0 = 旧薄壁位移档（A/B）。
#define VPT_GLASS_REAL_TRAVERSAL 1
#endif
#if defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_TWO_INTERFACE_REFRACT && VPT_GLASS_REAL_TRAVERSAL && ORION_GLASS_CLUSTER_BLACK_FIX
#define GLASS_CAMERA_WALK 1
#else
#define GLASS_CAMERA_WALK 0
#endif
#define GLASS_MEDIA_ACTIVE (GLASS_CAMERA_WALK && ORION_GLASS_MEDIUM_TRANSPORT)

// Keep the optical path integral independent of surface effects and extra rays.
#ifndef ORION_GLASS_DETAIL
#define ORION_GLASS_DETAIL 1
#endif
#define GLASS_DETAIL_ACTIVE (GLASS_CAMERA_WALK && ORION_GLASS_DETAIL)
#if GLASS_DETAIL_ACTIVE
#include "rgen_glass_detail.glsl"
#endif
#define GLASS_PROFILE_DIAG (GLASS_CAMERA_WALK && ORION_GLASS_MEDIUM_TRANSPORT == 3)
#if GLASS_PROFILE_DIAG
bool glassBadRange(vec3 v)
{
    return any(isnan(v)) || any(isinf(v));
}

// bit 0: later volume face, bit 1: positive integral, bit 2: non-finite.
// Distinguish a volume at the front from one reached through a window.
vec3 glassProfileColor(int first, uint events, vec3 weight, vec3 scatter, vec3 reflected)
{
    if((events & 4u) != 0u || glassBadRange(weight) || glassBadRange(scatter) ||
       glassBadRange(reflected)) return vec3(1.0,0.0,1.0);
    if(first < 0 || first > 4) return vec3(0.0,1.0,1.0);
    if(first >= 2) return (events & 2u) != 0u ? vec3(1.0,0.28,0.0) : vec3(1.0,0.85,0.0);
    if((events & 2u) != 0u) return vec3(1.0,0.0,0.0);
    if((events & 1u) != 0u) return vec3(1.0,0.85,0.0);
    return first == 1 ? vec3(0.0,0.12,1.0) : vec3(0.0,0.65,0.0);
}
#endif
// SectionCompilerMixin.rtx$contactMedium: 0 unknown / pane, 1..5 profile+1.
// Never reinterpret emitter pose or partial-block coverage as a medium.
int glassContactProfile(uint word)
{
    uint tag = word >> 27u;
    // A baked light-guide tip remains full glass for medium transitions.
    if(filteredGuideTip(word) || ((word & 3u) == 2u && tag >= 16u && tag <= 21u)) return 0;
    return (word & 63u) == 2u && tag >= 1u && tag <= 5u ? int(tag)-1 : -1;
}

#if GLASS_MEDIA_ACTIVE
// Architectural panes use the original face filter exactly once per entry.
// Only ice, slime and honey accumulate extinction along interior segments.
bool glassUsesVolume(int profile)
{
#if ORION_GLASS_MEDIUM_TRANSPORT == 2
    // A live invocation cannot belong to a zero-width launch. Inspect SPIR-V
    // for the retained branch; this does not constrain driver optimization.
    return profile >= 2 && profile <= 4 && gl_LaunchSizeEXT.x == 0u;
#else
    return profile >= 2 && profile <= 4;
#endif
}

// Integrate only a segment known to be inside a body. One block is the
// reference distance for both dye and the existing transmission weights.
// A finite optical budget follows the run across culled internal faces.
void glassMediumSegment(int profile, vec3 dye, float distanceBlocks, bool singleCell,
                        inout float remaining, inout vec3 throughput, inout vec3 scatter)
{
    float d = clamp(distanceBlocks, 0.0, remaining);
    remaining -= d;
    if(d <= 0.0 || (profile == 0 && all(equal(dye,vec3(1.0))))) return;
    float bodyT = pow(getTransparentProfileTransmission(profile),d);
    vec3 dyeT = glassThinBeerAttenuation(dye,d);
#if VPT_GLASS_VOLUMETRIC_SSS
    float weight = singleCell ? getTransparentProfileSubsurfaceWeight(profile) : 0.0;
    if(weight > 0.0)
    {
        // Homogeneous source integral. Only body extinction scatters;
        // dye absorption cannot create light. Account for upstream filters.
        vec3 sigmaD = -log(max(dye,vec3(GLASS_THINWALL_TINT_FLOOR)));
        float sigmaB = -log(getTransparentProfileTransmission(profile));
        vec3 source = weight*getSurfaceAmbientRadiance()*mix(dye,vec3(1.0),0.5);
        scatter += throughput * source * (1.0-bodyT*dyeT) * (sigmaB/(sigmaB+sigmaD));
    }
#endif
    throughput *= bodyT*dyeT;
}
#endif

// ----------------------------------------------------------------------------
// 主入口：玻璃面命中后的完整辐射
//
//   C = F * L_reflect + (1 - F) * Tint * L_transmitted        （每个板面只付一次）
//
// L_reflect   : 一条确定性镜像射线（复用 traceGlassSceneReflectionOneRay，
//               它同时导出 RR 的反射端点 guide 与反射命中距离）。
// L_transmitted: **平行板折射**——入射面折射一次求位移，穿过板厚后出射方向
//               恢复成入射方向，再继续走查。没有临界角、没有 TIR、没有第二份
//               Fresnel / eta^2，因此不会因为"没认出出射面"而整块变黑。
// ----------------------------------------------------------------------------
// 所有玻璃族（普通玻璃 / 染色玻璃 / 遮光玻璃 / 冰 / 粘液 / 蜂蜜 / 地狱门）
// 共用这一条路：贴图 alpha 只当覆盖率，Fresnel 与位移由 IOR 决定。
#if !defined(ORION_K2_TRANSPORT) && ORION_GLASS_RADIANCE_DOMINANCE_FIX
bool g_glassReflectionDominatesPixel = false;
#endif
#ifndef ORION_GLASS_K2_HANDOFF
#define ORION_GLASS_K2_HANDOFF 1
#endif
#ifndef ORION_GLASS_ANALYTIC_MV
#define ORION_GLASS_ANALYTIC_MV 1
#endif
#ifndef ORION_GLASS_EXIT_DIR_CLAMP
#define ORION_GLASS_EXIT_DIR_CLAMP 0
#endif
#ifndef ORION_GLASS_REFL_LUMA_DOMINANCE
#define ORION_GLASS_REFL_LUMA_DOMINANCE 1
#endif
bool glassStraightGel(int profile)
{
    return profile == 3 || profile == 4;
}

#if defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF
// Negative = no transmissive miss, zero = sky, positive = voxel LOD hit.
float g_glassFogT = -1.0;
bool g_glassHandoffActive = false;
vec3 g_glassHandoffOrigin = vec3(0.0);
vec3 g_glassHandoffDir = vec3(0.0, 0.0, -1.0);
float g_glassHandoffOpticalDist = 0.0;
float g_glassHandoffCamDist = 0.0;
vec3 g_glassHandoffReflection = vec3(0.0);
vec3 g_glassHandoffThroughput = vec3(1.0);
float g_glassHandoffFresnel = 0.0;
float g_glassHandoffReflDist = 65504.0;
uint g_glassHandoffFlags = 0u;
#if ORION_GLASS_ANALYTIC_MV
// A dense gel absorbs transmitted light even at normal incidence. A dark
// receiver does not turn it into a mirror. Keep the transmitted depth/MV
// paired across the block; the reflected lobe has its own specular MV.
bool glassUseReflectedGuides(int profile, float fresnel, vec3 transmission, vec3 reflection)
{
    if(glassStraightGel(profile)) return false;
    const vec3 luma = vec3(0.2126, 0.7152, 0.0722);
    float transmitted = dot(transmission, luma);
#if ORION_GLASS_REFL_LUMA_DOMINANCE
    float reflected = dot(max(reflection, vec3(0.0)), luma);
    return fresnel >= 0.55 || transmitted < 0.15 ||
           (reflected >= 1.25 && fresnel >= 0.08);
#else
    return fresnel >= 0.72 || transmitted < 0.15;
#endif
}

vec3 g_glassMvEntryPos = vec3(0.0);
vec3 g_glassMvEntryNormal = vec3(0.0, 0.0, -1.0);
float g_glassMvEntryIor = 1.5;
bool g_glassMvHasExit = false;
bool g_glassMvPathAnalyticValid = false;
vec3 g_glassMvExitPosUnfolded = vec3(0.0);
vec3 g_glassMvExitNormalUnfolded = vec3(0.0, 0.0, -1.0);
vec3 g_glassMvBgPosUnfolded = vec3(0.0);
bool g_glassMvBgHitFinite = false;
uint g_glassMvAxisFlipMask = 0u;

void glassBuildTangentBasis(vec3 n, out vec3 tU, out vec3 tV)
{
    const float s = (n.z >= 0.0) ? 1.0 : -1.0;
    const float a = -1.0 / (s + n.z);
    const float b = n.x * n.y * a;
    tU = vec3(1.0 + s * n.x * n.x * a, s * b, -s * n.x);
    tV = vec3(b, s + n.y * n.y * a, -n.y);
}

bool glassSafeInvSPDMat2(mat2 M, out mat2 invM)
{
    const float det = M[0][0] * M[1][1] - M[1][0] * M[0][1];
    if(M[0][0] <= 1.0e-8 || det <= 1.0e-10)
    {
        return false;
    }
    const float invDet = 1.0 / det;
    invM = mat2(
        vec2( M[1][1], -M[0][1]) * invDet,
        vec2(-M[1][0],  M[0][0]) * invDet
    );
    return true;
}

bool glassSolveParallelSlabPrevEntry(
    vec3 C_prev, vec3 P1, vec3 n1, vec3 P2_star, vec3 Pbg_star,
    float nIor, vec3 curEntryDir, out vec3 outP1Prev)
{
    const float z1 = dot(P1 - C_prev, n1);
    const float t  = dot(P2_star - P1, n1);
    const float z2 = dot(Pbg_star - P2_star, n1);
    if(z1 <= 1.0e-4 || t <= 1.0e-4 || z2 < -1.0e-3)
    {
        return false;
    }

    const float za    = z1 + max(z2, 0.0);
    const vec3  v     = Pbg_star - C_prev;
    const vec3  vPerp = v - n1 * dot(v, n1);
    const float R     = length(vPerp);
    if(R < 1.0e-6)
    {
        outP1Prev = C_prev + n1 * z1;
        return true;
    }

    const vec3  ePerp  = vPerp / R;
    const float n2     = nIor * nIor;
    const float uMax   = min(R * inversesqrt(R * R + za * za), 0.9995);
    const float curCos = clamp(dot(curEntryDir, n1), 0.0, 1.0);
    float u = min(sqrt(max(0.0, 1.0 - curCos * curCos)), uMax * 0.999);

    for(int iter = 0; iter < 3; ++iter)
    {
        const float invS1 = inversesqrt(max(1.0 - u * u, 1.0e-6));
        const float invS2 = inversesqrt(max(n2  - u * u, 1.0e-6));
        const float f  = za * u * invS1 + t * u * invS2 - R;
        const float df = za * (invS1 * invS1 * invS1) + t * n2 * (invS2 * invS2 * invS2);
        u = clamp(u - f / max(df, 1.0e-6), 0.0, uMax);
    }

    const float tanI = u * inversesqrt(max(1.0 - u * u, 1.0e-6));
    outP1Prev = C_prev + n1 * z1 + ePerp * (z1 * tanI);
    return true;
}

bool glassSolveTwoPlaneFermatPrevEntry(
    vec3 C_cur, vec3 C_prev, vec3 P1, vec3 n1, vec3 P2_star, vec3 n2_star,
    vec3 Pbg_star, float nIor, out vec3 outP1Prev)
{
    if(dot(P1 - C_prev, n1) <= 1.0e-3 || dot(Pbg_star - P2_star, n2_star) <= 1.0e-3)
    {
        return false;
    }

    vec3 u1, v1, u2, v2;
    glassBuildTangentBasis(n1, u1, v1);
    glassBuildTangentBasis(n2_star, u2, v2);

    const mat2 C12 = mat2(
        vec2(dot(u1, u2), dot(v1, u2)),
        vec2(dot(u1, v2), dot(v1, v2))
    );

    const float camMove = length(C_cur - C_prev);
    const float stepCap = max(2.5 * camMove + 0.15, 0.5);

    vec3 X1 = P1;
    vec3 X2 = P2_star;

    for(int iter = 0; iter < 2; ++iter)
    {
        const vec3  w0 = X1 - C_prev;
        const vec3  w1 = X2 - X1;
        const vec3  w2 = Pbg_star - X2;
        const float l0 = length(w0);
        const float l1 = length(w1);
        const float l2 = length(w2);
        if(l0 <= 1.0e-4 || l1 <= 1.0e-5 || l2 <= 1.0e-4)
        {
            return false;
        }

        const vec3 d0 = w0 / l0;
        const vec3 d1 = w1 / l1;
        const vec3 d2 = w2 / l2;
        if(dot(d0, n1) <= 0.05 || dot(d2, n2_star) <= 0.05)
        {
            return false;
        }

        const vec2 a0 = vec2(dot(u1, d0), dot(v1, d0));
        const vec2 a1 = vec2(dot(u1, d1), dot(v1, d1));
        const vec2 b1 = vec2(dot(u2, d1), dot(v2, d1));
        const vec2 b2 = vec2(dot(u2, d2), dot(v2, d2));

        const vec2 g1 = a0 - nIor * a1;
        const vec2 g2 = nIor * b1 - b2;

        const float invL0  = 1.0 / l0;
        const float nInvL1 = nIor / max(l1, 0.02);
        const float invL2  = 1.0 / l2;

        const mat2 A = invL0  * (mat2(1.0) - outerProduct(a0, a0))
                     + nInvL1 * (mat2(1.0) - outerProduct(a1, a1));
        const mat2 D = nInvL1 * (mat2(1.0) - outerProduct(b1, b1))
                     + invL2  * (mat2(1.0) - outerProduct(b2, b2));
        const mat2 B = -nInvL1 * (C12 - outerProduct(a1, b1));

        mat2 Dinv, Sinv;
        if(!glassSafeInvSPDMat2(D, Dinv))
        {
            return false;
        }
        const mat2 BDinv = B * Dinv;
        const mat2 Bt    = transpose(B);
        const mat2 S     = A - BDinv * Bt;
        if(!glassSafeInvSPDMat2(S, Sinv))
        {
            return false;
        }

        vec2 dq1 = -(Sinv * (g1 - BDinv * g2));
        vec2 dq2 = -(Dinv * (g2 + Bt * dq1));

        const float stepNorm = max(length(dq1), length(dq2));
        if(stepNorm > stepCap)
        {
            const float scale = stepCap / stepNorm;
            dq1 *= scale;
            dq2 *= scale;
        }

        X1 += u1 * dq1.x + v1 * dq1.y;
        X2 += u2 * dq2.x + v2 * dq2.y;
    }

    const vec3 w0f = X1 - C_prev;
    const vec3 w1f = X2 - X1;
    const vec3 w2f = Pbg_star - X2;
    if(dot(w0f, n1) <= 1.0e-3 ||
       dot(w1f, n1) <= 0.0    || dot(w1f, n2_star) <= 0.0 ||
       dot(w2f, n2_star) <= 1.0e-3)
    {
        return false;
    }

    const vec3 d0f = normalize(w0f);
    const vec3 d1f = normalize(w1f);
    const vec3 d2f = normalize(w2f);
    const vec2 res1 = vec2(dot(u1, d0f - nIor * d1f), dot(v1, d0f - nIor * d1f));
    const vec2 res2 = vec2(dot(u2, nIor * d1f - d2f), dot(v2, nIor * d1f - d2f));
    if(dot(res1, res1) > 2.5e-3 || dot(res2, res2) > 2.5e-3)
    {
        return false;
    }

    outP1Prev = X1;
    return true;
}
#endif
#endif
#include "glass_face_state.glsl"
// Continue the actual transmitted ray, not the camera ray used by LOD composition.
// Match the secondary voxel tracer's near exclusion and preserve the miss sky.
vec3 glassTransmissionMiss(vec3 rayOrigin, vec3 rayDir, vec3 sunDir,
                           float rayMax, vec3 sky)
{
#if ORION_FAR_VOXEL_RT_PHASE2 && !defined(ORION_K2I_COMPOSE_COMPUTE)
#if defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF
    g_glassFogT = 0.0;
    g_glassHandoffOrigin = rayOrigin;
    g_glassHandoffDir = rayDir;
#endif
    if(int(cam.dhFarFieldLight.x + 0.5) == 16 && farLodParams.activeFlag != 0u)
    {
        float limit = min(rayMax, farLodParams.maxTraceDist);
        float farT;
        vec3 farRadiance;
        if(limit > 4.0 && farLodTraceRadiance(rayOrigin, rayDir, sunDir,
            4.0, limit, true, false, farT, farRadiance))
        {
#if defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF
            g_glassFogT = farT;
#endif
            return farRadiance;
        }
    }
#endif
    return sky;
}

vec3 tracePrimaryDielectricGlassRadiance(
    vec3 glassSurfacePosition,
    vec3 rayDirection,
    vec3 glassNormal,
    vec3 reflectionNormal,
    vec3 glassTint,
    float glassRoughness,
    int transparentProfile,
    vec3 sunDirection,
    vec3 historyKeyPosition,
    out WaterTransmissionInfo transmissionInfo
#if RR_STABLE_GLASS_RADIANCE
    , out vec3 stableGlassRadiance
#endif
)
{
#if RR_STABLE_GLASS_RADIANCE
    stableGlassRadiance = vec3(0.0);
#endif
#if !defined(ORION_K2_TRANSPORT) && ORION_GLASS_RADIANCE_DOMINANCE_FIX
    g_glassReflectionDominatesPixel = false;
#endif
#if defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF
    g_glassFogT = -1.0;
    g_glassHandoffActive = false;
    g_glassHandoffCamDist = 0.0;
#if ORION_GLASS_ANALYTIC_MV
    g_glassMvHasExit = false;
    g_glassMvPathAnalyticValid = false;
    g_glassMvBgHitFinite = false;
    g_glassMvAxisFlipMask = 0u;
#endif
#endif
    transmissionInfo.waterPathLength = 0.0;
    transmissionInfo.receiverWorldPos = vec3(0.0);
    transmissionInfo.receiverNormal = vec3(0.0, 1.0, 0.0);
    transmissionInfo.receiverViewDirection = vec3(0.0, 0.0, 1.0);
    transmissionInfo.receiverAlbedo = vec3(0.0);
    transmissionInfo.receiverRoughness = 1.0;
    transmissionInfo.receiverF0Metal = 0.0;
    transmissionInfo.reachedUnderwaterReceiver = 0.0;
    transmissionInfo.waterSunVisibility = 1.0;
    transmissionInfo.receiverSelfEmissionRadiance = vec3(0.0);
    transmissionInfo.cameraWaterColumnTransmittance = vec3(-1.0);
    transmissionInfo.receiverSunTransmittance = vec3(0.0);
    transmissionInfo.receiverSunTransmittanceValid = 0.0;

    const vec3 viewDirection = normalize(rayDirection);

    // 界面法线：**着色法线**（material_resolve 已把它翻到朝向来向）。
    // 旧模型用 vptGeometricFaceNormalFromRay() 把命中点吸附到最近的体素格子面，
    // 1/16 厚的玻璃板在不同像素上会吸附到不同轴 ⇒ 法线逐像素跳变 ⇒ 三角形花纹。
    vec3 entryNormal = normalize(glassNormal);
    if(dot(entryNormal, entryNormal) < 0.5)
    {
        entryNormal = -viewDirection;
    }
    if(dot(entryNormal, viewDirection) > 0.0)
    {
        entryNormal = -entryNormal;
    }

    // 进入介质：空气 -> 该玻璃体的 IOR（玻璃 1.5 / 冰 1.309）。
#if GLASS_MEDIA_ACTIVE || GLASS_DETAIL_ACTIVE
    const vec3 flatEntryNormal = entryNormal;
#endif
#if GLASS_DETAIL_ACTIVE
    const float detailDist = length(glassSurfacePosition-cam.viewInverse[3].xyz);
    entryNormal = glassDetailNormal(glassSurfacePosition,entryNormal,viewDirection,transparentProfile,detailDist);
    float glassBodyLength = 0.0;
    int glassTirCount = 0;
#if GLASS_WALL_RAIN
    bool rainExitPending = transparentProfile <= 1 && detailDist < 16.0 &&
        rainWallEnabled() && cam.surfacePrecipitation.x > 0.01;
#endif
#endif
    const float entryIor = max(glassIorForProfile(transparentProfile), 1.0);
    const float entryCosine = clamp(dot(-viewDirection, entryNormal), 1.0e-4, 1.0);
#ifndef VPT_GLASS_MAX_FRESNEL
// 入射 Fresnel 上限。法线接近切向 / 命中点落在格边界时 F 会被算到 ≈1，
// 透射于是拿到 (1-F)≈0 ⇒ 整片纯黑（2026-11-03 用户实测）。
//
// 2026-11-13（对齐参考实现 Caustica-rewrite trace_transport.slang:84-93）：
// 参考的界面瓣是**精确 Fresnel、无钳制**（reflection = boundaryWeight × F，
// F 由 traceFresnel 精确公式给出）。0.35 的旧档把 78° 以上的真实反射全部
// 压平——而玻璃反射恰恰是在掠射角才肉眼可见（F(60°)=0.10, F(75°)=0.26,
// F(85°)=0.61）。11-03 黑片伪影的根因是退化法线（11-12 已改用 shading
// normal），不在 Fresnel 本身；0.9 只拦病态退化（F≥0.9 ⇒ 透射 <10% 的
// 整片黑），88° 以内的全部真实角度物理不变。
// A/B：-DVPT_GLASS_MAX_FRESNEL=1.0（= 参考档，纯物理）；
//      -DVPT_GLASS_MAX_FRESNEL=0.35（= 2026-11-03 旧档）。
#define VPT_GLASS_MAX_FRESNEL 0.9
#endif
    const float entryFresnelRaw =
        glassDielectricFresnel(entryCosine, 1.0, entryIor);
    const float entryFresnel =
        clamp(entryFresnelRaw, 0.0, VPT_GLASS_MAX_FRESNEL);
    const vec3 surfaceTint = computeGlassBlockTransmission(
        glassTint,
        1.0,
        transparentProfile);

    vec3 slabReflection;
#if !defined(ORION_K2_TRANSPORT) && ORION_GLASS_TWO_INTERFACE_REFRACT && ORION_GLASS_REMIX_PSTR_GUIDES
    // Match dxvk-remix (!isThinWalled): reflection uses single-interface Fresnel
    // since two-interface transmission already pays (1 - F_in) * (1 - F_out).
    slabReflection = vec3(entryFresnel);
#else
    vec3 slabTransmissionUnused;
    glassThinSheetFactorsScalarF(
        entryFresnel,
        surfaceTint,
        slabReflection,
        slabTransmissionUnused);
    slabReflection = clamp(slabReflection, vec3(0.0), vec3(VPT_GLASS_MAX_FRESNEL));
#endif

    rrGlassPaneFresnel = clamp(
        dot(slabReflection, vec3(0.2126, 0.7152, 0.0722)),
        0.0,
        VPT_GLASS_MAX_FRESNEL);
    rrGlassPaneTransmissionFilter =
        clamp((1.0 - entryFresnel) * surfaceTint, vec3(0.0), vec3(1.0));

#if GI_GLASS_DOMINANT_GUIDE
    // RR 的端点归属判据：两瓣的能量权重由同一份 Fresnel 分配给出。
    glassLobeReflectionWeight = slabReflection;
    glassLobeTransmissionWeight = vec3(1.0 - entryFresnel) * surfaceTint;
    glassLobeWeightsValid = true;
#endif

    const float glassCamDist = length(glassSurfacePosition - cam.viewInverse[3].xyz);
    // SectionCompiler bakes the exit direction in pairs (+X,-X,+Y,-Y,+Z,-Z).
    // Only the outward cap emits directly. Keep it in the stable surface term
    // for both inline transmission and K1 -> K2 handoff.
    vec3 guideExit = vec3(0.0);
    if(transparentProfile <= 1 && glassCamDist < 32.0)
    {
        uint tip;
        if(vptReadSourceVoxel(ivec3(floor(glassSurfacePosition - entryNormal * 0.02)), tip)
            && (tip & 3u) == 2u && (tip >> 27u) >= 16u && ((tip >> 27u) & 7u) < 6u)
        {
            uint face = (tip >> 27u) & 7u;
            float facing = entryNormal[face >> 1u] * ((face & 1u) == 0u ? 1.0 : -1.0);
            uint kind = (tip >> 6u) & 31u;
            float level = float((tip >> 2u) & 15u);
            guideExit = vliDecodeEmitterColor(kind) * (filteredGuideTip(tip) ? guideFilter(tip) : surfaceTint) *
                (3.2 * LOCAL_LIGHT_ENERGY_SCALE * localLightIntensity() *
                 localLightProfileBrightness(kind, level) * max(facing, 0.0) *
                 (1.0 - entryFresnel) * (1.0 - smoothstep(24.0, 32.0, glassCamDist)));
        }
    }

    // ---------------- 反射瓣（确定性） ----------------
    // 掠射端就算 F 很小也保留这条射线：它是 RR 反射端点 guide 与
    // rrGlassReflectionHitDistance 的唯一来源。
#ifndef VPT_GLASS_REFLECTION
#define VPT_GLASS_REFLECTION 1
#endif
    vec3 reflectionRadiance = vec3(0.0);
    vec3 sunSpecularGlint = vec3(0.0);
#if VPT_GLASS_REFLECTION
    // Keep bevels and rain, but apply the LabPBR slope only to reflection.
    vec3 reflectionN = entryNormal;
    if(any(notEqual(reflectionNormal, glassNormal)))
    {
        vec3 candidate = reflectionNormal + (entryNormal - normalize(glassNormal));
        if(dot(candidate, viewDirection) < -1e-4 &&
           dot(reflect(viewDirection, normalize(candidate)), glassNormal) > 0.0)
            reflectionN = normalize(candidate);
    }
    if(entryFresnel > 1.0e-4)
    {
        // 2026-11-27: 取消假天空短路，全距离/全角度统一走确定性极速反射射线，
        // 保证玻璃反射永不消失。
        reflectionRadiance =
            traceGlassSceneReflectionOneRay(
                glassSurfacePosition,
                reflectionN,
                -viewDirection,
                sunDirection);

        // Narrow shadow-tested direct-sun GGX glint (gated by dot(R, L) > 0.92
        // so >98% of translucent pixels pay zero extra shadow rays).
        const vec3 reflV = -viewDirection;
        const vec3 reflL = normalize(sunDirection);
        const float reflNdotL = max(dot(reflectionN, reflL), 0.0);
        const vec3 reflDir = reflect(viewDirection, reflectionN);
        if(reflL.y > 0.0 && reflNdotL > 0.0 && dot(reflDir, reflL) > 0.92)
        {
            const float sunRoughness = transparentProfile <= 1
                ? clamp(glassRoughness, 0.04, 1.0) : 0.04;
            const vec3 reflH = normalize(reflV + reflL);
            const float reflVdotH = max(dot(reflV, reflH), 0.0);
            const float reflSunF = glassDielectricFresnel(reflVdotH, 1.0, entryIor);
            const float reflD = distributionGGX(reflectionN, reflH, sunRoughness);
            const float reflG = geometrySmith(reflectionN, reflV, reflL, sunRoughness);
            const float reflSpecBrdf =
                (reflD * reflG * reflSunF) / max(4.0 * max(dot(reflectionN, reflV), 0.0) * reflNdotL, 1.0e-4);
            if(reflSpecBrdf * reflNdotL > 1.0e-4)
            {
                const vec3 sunTrans = traceSunTransmittanceAir(
                    glassSurfacePosition + entryNormal * 0.02,
                    reflL);
                if(max(sunTrans.r, max(sunTrans.g, sunTrans.b)) > 0.0)
                {
                    const vec3 sunRad =
                        getTimeDrivenSkyLightColor() *
                        3.2 *
                        getTimeDrivenSkyLightRadianceScale() *
                        sunTrans *
                        c3CloudSunTransmittance(glassSurfacePosition + entryNormal * 0.02, reflL);
                    sunSpecularGlint = min(sunRad * reflSpecBrdf * reflNdotL, vec3(6.0));
                }
            }
        }
    }
#endif

    // ---------------- 透射瓣（平行板） ----------------
    // 每个板面只付一次 (1-F)·tint；出射方向不改变，所以什么都不用再乘。
#if GLASS_MEDIA_ACTIVE || GLASS_DETAIL_ACTIVE
    vec3 mediumScatter = vec3(0.0);
#endif
#if GLASS_MEDIA_ACTIVE
    vec3 throughput = glassUsesVolume(transparentProfile)
        ? vec3(1.0-entryFresnel) : (1.0-entryFresnel)*surfaceTint;
    int mediumProfile = transparentProfile;
#if GLASS_PROFILE_DIAG
    uint profileEvents = 0u;
#endif
    vec3 mediumDye = surfaceTint;
    float mediumRemaining = 3.5;
    float unmatchedThickness = glassSlabThicknessFromFace(glassSurfacePosition,flatEntryNormal);
#else
    vec3 throughput = (1.0 - entryFresnel) * surfaceTint;
#endif
    vec3 transmittedRadiance = vec3(0.0);

#ifndef VPT_GLASS_TRANSMIT_BENT
// 透射方向弯折开关。0 = 旧档（钉死原视线方向：只挪起点，正入射时横向位移
// 恒为 0 ⇒ 观感"没有折射"，2026-11-13 用户复测确认）。
// 1 = 沿折射方向走（参考实现 trace_transport.slang:88 的 transmittedDirection
// = refract(...)；也是旧 v3 弯折模型 glassWalkExitDirection = refract(...) 的
// 语义）——"看得见的折射"就是这条弯折视线。
#define VPT_GLASS_TRANSMIT_BENT 1
#endif
#ifndef VPT_GLASS_BENT_STRENGTH
// 弯折强度（0~1）：1 = 完整折射方向，0.5 = 与视线方向各半。
// 觉得背景位移过强时调小：-DVPT_GLASS_BENT_STRENGTH=0.5。
#define VPT_GLASS_BENT_STRENGTH 1.0
#endif

    // 从"穿过第一块板"之后的点开始沿**透射方向**继续。
    vec3 travelDirection = viewDirection;
#if VPT_GLASS_TRANSMIT_BENT
    // Keep the surface Fresnel and tint, but don't send adjacent gel samples
    // down unrelated paths when they cross a side/bottom TIR boundary.
    if(!glassStraightGel(transparentProfile))
    {
        const vec3 bentDirection = refract(
            viewDirection,
            entryNormal,
            1.0 / max(entryIor, 1.0e-6));
        if(dot(bentDirection, bentDirection) > 1.0e-8)
        {
            travelDirection = normalize(mix(
                viewDirection,
                normalize(bentDirection),
                clamp(VPT_GLASS_BENT_STRENGTH, 0.0, 1.0)));
        }
    }
#endif
#if GLASS_DETAIL_ACTIVE && (!GLASS_MEDIA_ACTIVE || ORION_GLASS_MEDIUM_TRANSPORT == 2)
    // Estimate the first slab only. Never use this length to recolor the
    // transmitted scene or to decide which boundary the walker hits.
    glassBodyLength = min(3.5, glassSlabThicknessFromFace(glassSurfacePosition, flatEntryNormal)
        / max(abs(dot(flatEntryNormal, travelDirection)), 0.25));
    if(transparentProfile >= 2 && transparentProfile <= 4 && detailDist < 36.0)
    {
        vec3 interior = glassSurfacePosition + travelDirection * min(0.19, glassBodyLength * 0.5);
        vec3 source = vec3(0.0);
#if GLASS_BACKLIGHT
        source = glassBackSource(interior, travelDirection, surfaceTint, detailDist, transparentProfile);
        // Only redirect light already removed by the original sheet tint.
        vec3 removed = (1.0-entryFresnel) * (vec3(1.0)-surfaceTint);
        mediumScatter += removed * source * getTransparentProfileSubsurfaceWeight(transparentProfile);
#endif
#if GLASS_INCLUSIONS
        if(transparentProfile == 2 && detailDist < 10.0)
        {
            float f = glassInclusion(interior, transparentProfile, detailDist);
            mediumScatter += throughput * f * (getSurfaceAmbientRadiance()+source);
            throughput *= 1.0-f;
        }
#endif
    }
#endif
#if GLASS_DETAIL_ACTIVE && GLASS_INCLUSIONS
    if(glassStraightGel(transparentProfile) && detailDist < 24.0)
    {
        // Anchor to the geometric hit, before the surface relief offset.
        vec2 core = glassGelInterior(historyKeyPosition,flatEntryNormal,viewDirection,
                                     transparentProfile,detailDist);
        mediumScatter += throughput * core.y * getSurfaceAmbientRadiance();
        throughput *= 1.0-core.x;
    }
#endif
    vec3 travelOrigin = glassSurfacePosition;
    bool reachedEndpoint = false;
    float accumulatedGlassOpticalDist = 0.0;
    bool nextStepSkipGlass = false;
#if !defined(ORION_K2_TRANSPORT) && ORION_GLASS_TWO_INTERFACE_REFRACT
    bool insideGlass = true;
    float currentIor = glassStraightGel(transparentProfile) ? 1.0 : entryIor;
    int currentGlassProfile = transparentProfile;
#endif
#if defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF && ORION_GLASS_ANALYTIC_MV
    g_glassMvEntryPos = glassSurfacePosition;
    g_glassMvEntryNormal = (dot(entryNormal, viewDirection) > 0.0)
        ? normalize(entryNormal)
        : -normalize(entryNormal);
    g_glassMvEntryIor = max(entryIor, 1.0001);
    mat3 gMvUnfoldRot = mat3(1.0);
    vec3 gMvUnfoldTrans = vec3(0.0);
    uint gMvAxisFlipMask = 0u;
    bool gMvHasExit = false;
    // Straight transmission uses the projected receiver at geometric depth.
    bool gMvPathAnalyticValid = !glassStraightGel(transparentProfile) &&
        (VPT_GLASS_BENT_STRENGTH >= 0.999);
    vec3 gMvExitPosUnfolded = vec3(0.0);
    vec3 gMvExitNormalUnfolded = vec3(0.0, 0.0, -1.0);
#endif

// 2026-12-31 Batch 10: Strip 100% unreachable inline water/opaque receiver shading
// (~485 lines after unconditional return in ORION_K1_GLASS_ONLY && ORION_GLASS_K2_HANDOFF)
// to slash rt_test_k1_glass[_ser].rgen.spv size & register pressure (0 behavioral change).
// Rollback: set ORION_K1_GLASS_DEAD_STRIP_OPT 0.
#ifndef ORION_K1_GLASS_DEAD_STRIP_OPT
#define ORION_K1_GLASS_DEAD_STRIP_OPT 1
#endif
#if !(ORION_K1_GLASS_DEAD_STRIP_OPT && defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF)
    bool hitOpaqueReceiver = false;
    vec3 opqHitPos = vec3(0.0);
    vec3 opqHitNormal = vec3(0.0, 1.0, 0.0);
    vec3 opqHitAlbedo = vec3(0.0);
    float opqHitRoughness = 1.0;
    float opqHitF0Metal = 0.0;
    vec3 opqHitEmission = vec3(0.0);
    float opqHitPomSelfShadow = 1.0;
#endif

    // 2026-12-14 堆叠半透明体修复：放宽多层玻璃/玻璃板堆叠步数上限（<28m:16 / 28~64m:10 / >=64m:6），
    // 普通 1~2 层玻璃窗提前退出零额外开销，避免深堆叠在 20m 处阶跃跳变。回退：置 0。
#ifndef ORION_GLASS_DIST_LOD_R10
#define ORION_GLASS_DIST_LOD_R10 1
#endif
// 2026-12-23 (§133): 玻璃主路径独立步数分级（与 UI「镜面弹射层数」完全解耦）：
//   <4m 保持 10 步（完整保留贴脸多层玻璃堆叠光追实验）、4-16m 8 步、>=16m 6 步；
//   同时收敛下方共面/体内跳步上限 12 → 4，压降近距贴脸大玻璃幕墙 k1g 尖峰，1-2 层普通窗零变化。回退：置 0。
#ifndef ORION_GLASS_DIST_LOD_V3
#define ORION_GLASS_DIST_LOD_V3 1
#endif
// 2026-12-22 (§126): 贴脸玻璃幕墙步数分层收敛（<12m 保持 16 步防近距堆叠光追实验跳变；
// 12-36m 10 步；>=36m 6 步），1-2 层普通窗依然提前退出零变化，压降高楼幕墙 k1g。回退：置 0。
#ifndef ORION_GLASS_DIST_LOD_V2
#define ORION_GLASS_DIST_LOD_V2 1
#endif
// 2026-12-30 Batch 6 (SIGGRAPH 2026 VRRT): Cap far (>=24m) skyscraper multi-pane
// curtain-wall glass traversal from 6 to 4 interfaces (1-2 layer windows exit early
// anyway; <24m stacked glass unchanged; Rule 11 glass RR guides untouched).
// Rollback: set ORION_GLASS_VRRT_S171_OPT 0.
#ifndef ORION_GLASS_VRRT_S171_OPT
#define ORION_GLASS_VRRT_S171_OPT 1
#endif
#if ORION_GLASS_DIST_LOD_V3
    const int baseGlassInterfaces =
        (glassCamDist < 4.0)
            ? 10
            : ((glassCamDist < 16.0)
                ? 8
#if ORION_GLASS_VRRT_S171_OPT
                : ((glassCamDist < 24.0) ? 6 : 4));
#else
                : 6);
#endif
#elif ORION_GLASS_DIST_LOD_V2
    const int baseGlassInterfaces =
        (glassCamDist < 12.0)
            ? 16
            : ((glassCamDist < 36.0) ? 10 : 6);
#elif ORION_GLASS_DIST_LOD_R10
    const int baseGlassInterfaces =
        (glassCamDist < 28.0)
            ? 16
            : ((glassCamDist < 64.0) ? 10 : 6);
#else
    const int baseGlassInterfaces =
        (glassCamDist < 24.0)
            ? 12
            : ((glassCamDist < 64.0) ? 8 : 6);
#endif
    const int effectiveGlassMaxInterfaces =
        (cam.frameCount != 0xFFFFFFFFu)
            ? min(VPT_GLASS_MAX_INTERFACES, baseGlassInterfaces)
            : 0;
    int internalGlassSkips = 0;
// 2026-12-29 Batch 2: Skyscraper curtain-wall k1g lossless tail cap (rollback: set ORION_GLASS_S168_CURTAIN_OPT 0):
// Distance-tier internal seam skips (<12m: 4, 12..32m: 2, >=32m: 1) and slightly earlier
// throughput cutoff (0.06) after 4+ distant tinted panes; preserves <12m stacked glass & RR guides 100%.
#ifndef ORION_GLASS_S168_CURTAIN_OPT
#define ORION_GLASS_S168_CURTAIN_OPT 1
#endif
#if ORION_GLASS_S168_CURTAIN_OPT
    const int maxInternalGlassSkips =
        (glassCamDist < 12.0) ? 4 : ((glassCamDist < 32.0) ? 2 : 1);
#else
    const int maxInternalGlassSkips = 4;
#endif

    for(int slabStep = 0; slabStep < effectiveGlassMaxInterfaces; ++slabStep)
    {
#if ORION_GLASS_S168_CURTAIN_OPT
        const float slabMinThroughput =
            (slabStep >= 4 && glassCamDist >= 24.0) ? 0.06 : 0.03;
        if(max(throughput.r, max(throughput.g, throughput.b)) < slabMinThroughput)
#else
        if(max(throughput.r, max(throughput.g, throughput.b)) < 0.03)
#endif
        {
            break;
        }
        // 当前板面：第一轮用入射面（已在函数入口算过 F），后续轮次用循环里遇到的
        // 新玻璃面重新算。这里先把"离开当前板"的位移做掉。
#ifndef VPT_GLASS_REFRACTION_MODEL
// 2 = 薄壁 + 常量厚度位移（**默认**，Remix 的 thinWallThickness 口径）
// 1 = 平行板（板厚由几何反推）
// 0 = 直穿（无位移）
#define VPT_GLASS_REFRACTION_MODEL 2
#endif
#ifndef VPT_GLASS_THIN_WALL_THICKNESS
// 薄壁名义厚度（格）。
// 2026-11-13 晚（用户复测"仍没有折射"）：0.05 = 1/20 格的位移在任何距离下都
// 不可见——"没有折射"是**数值**问题而非链路问题。提到 0.3（上限 0.15，见下）：
// 0.15 > 玻璃板厚 0.125 ⇒ 续射线起点越过出射面，玻璃板变成单界面——
// 顺带修掉染色玻璃"入射面 + 出射面各付一次 dye/Fresnel"的双重染色（旧 0.03
// 位移时起点仍在板内 ⇒ 出射面被再次命中 ⇒ 染色按 dye×dye 重复乘）。
// A/B：-DVPT_GLASS_THIN_WALL_THICKNESS=0.05 回旧档。
#define VPT_GLASS_THIN_WALL_THICKNESS 0.3
#endif
#ifndef VPT_GLASS_CLEAR_REFRACTION
// 2026-11-13（用户要求）：清玻璃（profile 0）也吃薄壁位移折射——与遮光玻璃/
// 冰/粘液/蜂蜜同一套 thinWallThickness 口径（位移 min(0.05/cos, 0.03) 格，
// 出射方向恢复入射方向）。清玻璃板厚 1/16 格 > 0.05 名义厚度，位移不会跨出
// 自己的格子（正入射时）。
// ⚠ 2026-11-12 曾因此旁路修掉"块尺度三角亮斑"；若那族伪影回归，回退：
//   -DVPT_GLASS_CLEAR_REFRACTION=0 ⇒ 恢复清玻璃零位移档。
#define VPT_GLASS_CLEAR_REFRACTION 1
#endif
#ifndef VPT_GLASS_CLEAR_NO_CLAMP
// 2026-11-13（用户报"折射里出现淡蓝色三角形/块状图案"）：清玻璃（profile 0）
// 的折射位移 ≤0.03 格，小于玻璃板半厚 0.0625 ⇒ 位移本身出不了玻璃板；真正把
// 续射线起点逐像素推来推去的是**格夹取**——floor(hitPos − N·0.02) 在"面正好
// 落在格边界"的清玻璃上会把起点推回玻璃格内 ⇒ 起点逐像素跳变 ⇒ 块尺度三角
// 亮带（11-12 记载的同一病灶；当时用"清玻璃零位移"整条绕过，今天用户要求
// 恢复清玻璃折射后回归）。这里保留位移、只对 profile 0 去掉夹取。
// A/B：-DVPT_GLASS_CLEAR_NO_CLAMP=0（回到带夹取档）。
#define VPT_GLASS_CLEAR_NO_CLAMP 1
#endif
#if VPT_GLASS_REFRACTION_MODEL != 0
        // 2026-11-12：普通清玻璃（profile 0）曾**不做任何位移**——板厚只有 1/16 格，
        // 当时观测到位移与板厚同量级 ⇒ 起点跨格 ⇒ 三角形亮斑。
        // 2026-11-13（用户要求 VPT_GLASS_CLEAR_REFRACTION=1）：清玻璃回到与致密
        // 介质同一套薄壁微位移（名义厚度 0.05 < 板厚 0.0625，正入射不跨格；
        // 掠射时位移被 min(...,0.03) 钳住）。回退：-DVPT_GLASS_CLEAR_REFRACTION=0。
#if !VPT_GLASS_REAL_TRAVERSAL
        if(slabStep == 0 &&
            (transparentProfile > 0 || VPT_GLASS_CLEAR_REFRACTION != 0))
        {
            vec3 insideDirection = refract(
                viewDirection,
                entryNormal,
                1.0 / max(entryIor, 1.0e-6));
            if(dot(insideDirection, insideDirection) < 1.0e-8)
            {
                insideDirection = viewDirection;
            }
            insideDirection = normalize(insideDirection);
            const float insideCosine = clamp(
                dot(insideDirection, -entryNormal), 0.05, 1.0);
#if VPT_GLASS_REFRACTION_MODEL == 2
            // 薄壁：厚度是**常量**，不从几何反推 ⇒ 位移有上界、与形状无关。
            const float slabThickness =
                max(VPT_GLASS_THIN_WALL_THICKNESS, 0.0);
#else
            const float slabThickness = clamp(
                glassSlabThicknessFromFace(glassSurfacePosition, entryNormal),
                0.01,
                2.0);
#endif
#ifndef VPT_GLASS_CLAMP_SLAB_EXIT
// 1 = 解析出射点夹在入射格内（**默认**）：薄板 + 大角度时出射点会落到相邻格，
//     续射线从实体内部起飞 ⇒ 那一整条三角形被当成"看到天空/背面" ⇒ 亮斑。
// 0 = 不夹（上一版行为，A/B 用）。
// ⚠ 2026-11-03 实测否决：夹取区间取自 floor(hitPos)，而玻璃面正好落在格边界上
// （顶面 y=5.0 属于 y∈[4,5] 的方块，floor 却给出 5）⇒ 起点被推到方块外，
// 逐行结果不同 ⇒ 整块玻璃出现横向黑带。保留代码供将来用**正确的格**重做，
// 默认关闭。
#define VPT_GLASS_CLAMP_SLAB_EXIT 0
#endif
#if VPT_GLASS_REFRACTION_MODEL == 2
            // 1) 位移长度上界：1/cos 在掠射时会把 0.05 放大成整整一格。
            const float insideTravel =
                min(slabThickness / insideCosine, 0.15);
            // 2) 起点夹在**入射格**内。格必须由"沿法线往内挪半格"求得 ——
            //    方块表面正好落在格边界上，直接 floor(pos) 会取到上方的格子。
#if VPT_GLASS_CLEAR_NO_CLAMP
            if(transparentProfile == 0)
            {
                // profile 0：不夹取（见 VPT_GLASS_CLEAR_NO_CLAMP 处的记载）。
                travelOrigin =
                    glassSurfacePosition + insideDirection * insideTravel;
            }
            else
#endif
            {
                const ivec3 entryCell =
                    ivec3(floor(glassSurfacePosition - entryNormal * 0.02));
                travelOrigin = clamp(
                    glassSurfacePosition + insideDirection * insideTravel,
                    vec3(entryCell) + vec3(0.002),
                    vec3(entryCell) + vec3(0.998));
            }
#else
            travelOrigin =
                glassSurfacePosition +
                insideDirection * (slabThickness / insideCosine);
#endif
#if VPT_GLASS_CLAMP_SLAB_EXIT
            {
                const vec3 entryCell = floor(glassSurfacePosition);
                travelOrigin = clamp(
                    travelOrigin,
                    entryCell + vec3(0.001),
                    entryCell + vec3(0.999));
            }
#endif
        }
#endif // !VPT_GLASS_REAL_TRAVERSAL
#endif // VPT_GLASS_REFRACTION_MODEL

        // 出射点之后再往前推一点，避免立刻自命中同一张面。
#if VPT_GLASS_REAL_TRAVERSAL
        // 真实遍历：起点就是真实命中点，只推 ε（tmin 兜底）。
        // 参考实现同样只做 ε 偏移，位移是漏光的唯一来源。
#if ORION_GLASS_REMIX_PSTR_GUIDES
        if(slabStep == 0)
        {
            travelOrigin += travelDirection * 0.002;
            accumulatedGlassOpticalDist += 0.002;
        }
#else
        travelOrigin += travelDirection * 0.002;
#endif
#else
        // 直穿模型下 travelOrigin 仍是入射点，这一推就是全部位移（约 3 cm）。
        travelOrigin += travelDirection * 0.03;
#endif

        hit.hitDistance = 1.0;
        hit.albedoPacked = packAlbedoUnorm(vec3(1.0));
        hit.state = makeTraceState(RT_PURPOSE_FULL) |
            RT_STATE_GI_NO_POM_BIT |
            RT_STATE_EXACT_RECEIVER_BIT;
#if defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF
        hit.state |= RT_STATE_K1_LANDING_BIT | RT_STATE_GLASS_HANDOFF_BIT;
#endif
        if(glassCamDist >= 32.0)
        {
            hit.state |= RT_STATE_GI_SKIP_CLOUDS_BIT;
        }

#if ORION_GLASS_REMIX_PSTR_GUIDES && !defined(ORION_K2_TRANSPORT) && ORION_GLASS_TWO_INTERFACE_REFRACT
        const uint stepCullMask = nextStepSkipGlass ? 0x04u : 0xcdu;
#if ORION_GLASS_CLUSTER_BLACK_FIX
        const float stepTmin = 0.0005;
#else
        const float stepTmin = nextStepSkipGlass ? 0.0005 : (insideGlass ? 0.002 : 0.004);
#endif
        nextStepSkipGlass = false;
#else
        const uint stepCullMask = 0xcdu;
        const float stepTmin = 0.01;
#endif

        const float slabRayTMax = overworldRayBoundTMax(travelOrigin, travelDirection, 10000.0);
// 2026-12-26 (§153): Enable hardware SER thread reordering on K1-Glass transmission loop
// (matches rgen_glass_reflection.glsl; eliminates warp divergence across k1_primary/translucent/rmiss
// on dense skyscraper glass curtain walls). Rollback: set ORION_GLASS_TRANSMIT_SER_OPT 0.
#ifndef ORION_GLASS_TRANSMIT_SER_OPT
#define ORION_GLASS_TRANSMIT_SER_OPT 1
#endif
#ifndef ORION_GLASS_S161_OPT
#define ORION_GLASS_S161_OPT 1
#endif
// 2026-12-29 Batch 4: 100% lossless 6-bit SER coherence hint encoding volumetric profile
// and insideGlass exit parity so Ada SER separates glass-exit vs air-to-pane shading.
// Rollback: set ORION_GLASS_S170_SER_COHERENCE_OPT 0.
#ifndef ORION_GLASS_S170_SER_COHERENCE_OPT
#define ORION_GLASS_S170_SER_COHERENCE_OPT 1
#endif
#if defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF && defined(RT_ENABLE_SER) && ORION_GLASS_TRANSMIT_SER_OPT
#if ORION_GLASS_S161_OPT
        const uint glassSlabSerHint =
#if ORION_GLASS_S170_SER_COHERENCE_OPT
#if !defined(ORION_K2_TRANSPORT) && ORION_GLASS_TWO_INTERFACE_REFRACT
            (uint(currentGlassProfile >= 2) << 5u) |
            (uint(insideGlass) << 4u) |
#endif
#endif
            (uint(slabStep > 0) << 3u) |
            (travelDirection.x >= 0.0 ? 1u : 0u) |
            (travelDirection.y >= 0.0 ? 2u : 0u) |
            (travelDirection.z >= 0.0 ? 4u : 0u);
#else
        const uint glassSlabSerHint = uint(slabStep);
#endif
#if ORION_SER_FUSED_ONLY
        serTraceRayOffset(
            travelOrigin,
            stepTmin,
            travelDirection,
            slabRayTMax,
            gl_RayFlagsNoneEXT,
            stepCullMask,
            glassSlabSerHint,
            5u
        );
#else
        if(cam.perfSerAb.z != 0u)
        {
            serTraceRayOffset(
                travelOrigin,
                stepTmin,
                travelDirection,
                slabRayTMax,
                gl_RayFlagsNoneEXT,
                stepCullMask,
                glassSlabSerHint,
                5u
            );
        }
        else
        {
            #ifdef ORION_RT_STAGE_COUNTERS
            rtCntRayIssued();
            #endif
            traceRayEXT(
                topLevelAS,
                gl_RayFlagsNoneEXT,
                stepCullMask,
                5u,
                0,
                0,
                travelOrigin,
                stepTmin,
                travelDirection,
                slabRayTMax,
                0
            );
        }
#endif
#else
        #ifdef ORION_RT_STAGE_COUNTERS
        rtCntRayIssued();
        #endif
        traceRayEXT(
            topLevelAS,
            gl_RayFlagsNoneEXT,
            stepCullMask,
#if defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF
            5u,
#else
            0,
#endif
            0,
            0,
            travelOrigin,
            stepTmin,
            travelDirection,
            slabRayTMax,
            0
        );
#endif

#if GLASS_MEDIA_ACTIVE
#if GLASS_PROFILE_DIAG
        // Record the face even if it is skipped as coplanar or is an exit.
        if(hit.hitDistance >= 0.0 && getHitClass(hit.state) == RT_HIT_TRANSLUCENT &&
           glassUsesVolume(int(getTransparentProfile(hit.state)))) profileEvents |= 1u;
        if(isnan(hit.hitDistance) || isinf(hit.hitDistance) ||
           isnan(unmatchedThickness) || isinf(unmatchedThickness)) profileEvents |= 4u;
#endif
        if(insideGlass && glassUsesVolume(mediumProfile))
        {
            // No exit triangle: never turn the path to a distant wall / sky
            // into kilometers of absorption. Use at most one nominal slab.
            bool boundary = hit.hitDistance >= 0.0 && getHitClass(hit.state) == RT_HIT_TRANSLUCENT;
            float segment = hit.hitDistance < 0.0 ? unmatchedThickness :
                (boundary ? hit.hitDistance : min(hit.hitDistance,unmatchedThickness));
            if(mediumDye.x < 0.0)
            {
                // A back face at a shared boundary only identified the old
                // medium. Recover the next body's filter from its exit face.
                mediumDye = boundary && int(getTransparentProfile(hit.state)) == mediumProfile
                    ? computeGlassBlockTransmission(unpackAlbedoUnorm(hit.albedoPacked),1.0,mediumProfile)
                    : vec3(1.0);
            }
#if GLASS_DETAIL_ACTIVE
            // Only the front dense body receives the extra near-field treatment.
            // Charge illumination against its lost transmission once.
            bool frontBody = glassBodyLength==0.0 && segment>0.004 && mediumProfile>=2 && mediumProfile<=4;
            vec3 incoming = throughput;
#endif
#if GLASS_PROFILE_DIAG
            float remainingBefore = mediumRemaining;
#endif
            vec3 firstPoint=travelOrigin+travelDirection*min(segment*0.5,0.004);
            bool singleCell=all(equal(floor(firstPoint),
                floor(travelOrigin+travelDirection*max(segment*0.5,segment-0.004))));
            glassMediumSegment(mediumProfile,mediumDye,segment,singleCell,mediumRemaining,throughput,mediumScatter);
#if GLASS_PROFILE_DIAG
            if(mediumRemaining < remainingBefore) profileEvents |= 2u;
            if(isnan(mediumRemaining) || isinf(mediumRemaining) ||
               glassBadRange(throughput) || glassBadRange(mediumScatter)) profileEvents |= 4u;
#endif
#if GLASS_DETAIL_ACTIVE
            if(frontBody && detailDist<36.0)
            {
                vec3 interior = travelOrigin+travelDirection*min(0.19,segment*0.5);
                vec3 source = vec3(0.0);
#if GLASS_BACKLIGHT
                source = glassBackSource(interior,travelDirection,mediumDye,detailDist,mediumProfile);
                mediumScatter += (incoming-throughput)*source*getTransparentProfileSubsurfaceWeight(mediumProfile);
#endif
#if GLASS_INCLUSIONS
                if(mediumProfile==2 && detailDist<10.0)
                {
                    float f = glassInclusion(interior,mediumProfile,detailDist);
                    mediumScatter += throughput*f*(getSurfaceAmbientRadiance()+source);
                    throughput *= 1.0-f;
                }
#endif
            }
            glassBodyLength += segment;
#endif
        }
#endif
        if(hit.hitDistance < 0.0)
        {
            // 天空 / 无命中：miss shader 已经把天空辐射写进 albedoPacked。
            transmittedRadiance += throughput * glassTransmissionMiss(
                travelOrigin, travelDirection, sunDirection, slabRayTMax,
                unpackAlbedoUnorm(hit.albedoPacked));
#if !defined(ORION_K2_TRANSPORT) && ORION_GLASS_TWO_INTERFACE_REFRACT
            rrGlassPaneTransmissionFilter =
                clamp(throughput, vec3(0.0), vec3(1.0));
#if GI_GLASS_DOMINANT_GUIDE
            glassLobeTransmissionWeight = rrGlassPaneTransmissionFilter;
#endif
#endif
            reachedEndpoint = true;
            break;
        }

#if ORION_GLASS_ANALYTIC_MV && !defined(ORION_K2_TRANSPORT) && ORION_GLASS_TWO_INTERFACE_REFRACT
        accumulatedGlassOpticalDist += insideGlass
            ? (hit.hitDistance / max(currentIor, 1.0))
            : hit.hitDistance;
#else
        accumulatedGlassOpticalDist += hit.hitDistance;
#endif
        const vec3 hitPosition = travelOrigin + travelDirection * hit.hitDistance;
        const uint hitState = hit.state;
        const uint hitClass = getHitClass(hitState);

        if(hitClass == RT_HIT_TRANSLUCENT)
        {
            // 共面重复面（相邻玻璃块的内部面没被剔除时会出现）：距离几乎为 0，
            // 再收一次 Fresnel/染色就会"越叠越黑"，这里直接穿过去。
#if ORION_GLASS_REMIX_PSTR_GUIDES
            if(hit.hitDistance < 0.004)
#else
            if(hit.hitDistance < 0.02)
#endif
            {
#if VPT_GLASS_REAL_TRAVERSAL
                // 共面跳过也只推 ε：0.03 的推进足以跳过一块 0.125 厚的玻璃板。
                travelOrigin = hitPosition + travelDirection * 0.002;
                accumulatedGlassOpticalDist += 0.002;
#if ORION_GLASS_CAUSTICA_VOLUME
#if ORION_GLASS_DIST_LOD_V3
                if(internalGlassSkips < maxInternalGlassSkips)
#else
                if(internalGlassSkips < 12)
#endif
                {
                    ++internalGlassSkips;
                    --slabStep;
                }
#endif
#else
                travelOrigin = hitPosition + travelDirection * 0.03;
#endif
                continue;
            }

            vec3 faceNormal = normalize(hit.normal);
            if(dot(faceNormal, faceNormal) < 0.5)
            {
                faceNormal = -travelDirection;
            }
#if !defined(ORION_K2_TRANSPORT) && ORION_GLASS_TWO_INTERFACE_REFRACT && VPT_GLASS_REAL_TRAVERSAL
            if(dot(faceNormal, travelDirection) > 0.0)
            {
                faceNormal = -faceNormal;
            }
            const float interfaceCosine =
                clamp(dot(-travelDirection, faceNormal), 1.0e-4, 1.0);

#if ORION_GLASS_CLUSTER_BLACK_FIX
            if(insideGlass)
            {
                const ivec3 inVoxelCoord =
                    ivec3(floor(hitPosition + faceNormal * 0.05));
                const ivec3 outVoxelCoord =
                    ivec3(floor(hitPosition - faceNormal * 0.05));
                const bool crossesVoxelBoundary =
                    any(notEqual(inVoxelCoord, outVoxelCoord));
                uint extVoxel = 0u;
                const bool extVoxelValid =
#if ORION_GLASS_PANE_EXIT_FIX
                    crossesVoxelBoundary &&
#endif
                    vptReadSourceVoxel(outVoxelCoord, extVoxel);
#ifndef ORION_GLASS_S166_OPT
#define ORION_GLASS_S166_OPT 1
#endif
#if GLASS_MEDIA_ACTIVE && ORION_GLASS_MEDIUM_CONTACT
                // A class-2 voxel alone can be foliage, a pane or water.
                // Require a tagged body on the far side of the actual face.
                int nextProfile = extVoxelValid ? glassContactProfile(extVoxel) : -1;
                bool front = getWaterEvent(hitState) == RT_WATER_AIR_TO_WATER;
                if(!extVoxelValid && crossesVoxelBoundary && front && hit.hitDistance < 1.15)
                    nextProfile = int(getTransparentProfile(hitState));
                bool nonGlassBehindGlass = false;
#if ORION_OPAQUE_VIS_FASTPATH && !defined(ORION_K2I_COMPOSE_COMPUTE)
#if ORION_GLASS_S166_OPT
                if(crossesVoxelBoundary && nextProfile >= 0 && (!extVoxelValid || ((extVoxel & 3u) == 2u)))
#else
                if(crossesVoxelBoundary && (!extVoxelValid || ((extVoxel & 3u) == 2u)))
#endif
                {
                    rayQueryEXT nonGlassProbe;
                    rayQueryInitializeEXT(
                        nonGlassProbe,
                        topLevelAS,
                        gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT,
                        0x04u,
                        hitPosition + faceNormal * 0.004,
                        0.0005,
                        -faceNormal,
                        0.20
                    );
                    while(rayQueryProceedEXT(nonGlassProbe)) {}
                    nonGlassBehindGlass =
                        (rayQueryGetIntersectionTypeEXT(nonGlassProbe, true) !=
                         gl_RayQueryCommittedIntersectionNoneEXT);
                }
#endif
                if(!nonGlassBehindGlass && crossesVoxelBoundary && nextProfile >= 0)
                {
                    float nextIndex = glassStraightGel(nextProfile) ? 1.0 : glassIorForProfile(nextProfile);
                    if(nextIndex != currentIor)
                    {
                        vec3 bent = refract(travelDirection,faceNormal,currentIor/nextIndex);
                        if(dot(bent,bent) < 1.0e-8)
                        {
                            // Stay in the incident medium. This bounce spends
                            // a normal interface step, never a free seam skip.
#if defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF && ORION_GLASS_ANALYTIC_MV
                            {
                                const vec3 u = normalize(faceNormal);
                                const mat3 Hm = mat3(1.0) - 2.0 * outerProduct(u, u);
                                const vec3 tm = (2.0 * dot(hitPosition, u)) * u;
                                gMvUnfoldTrans += gMvUnfoldRot * tm;
                                gMvUnfoldRot = gMvUnfoldRot * Hm;
                                if(abs(u.x) > 0.99)      gMvAxisFlipMask ^= 1u;
                                else if(abs(u.y) > 0.99) gMvAxisFlipMask ^= 2u;
                                else if(abs(u.z) > 0.99) gMvAxisFlipMask ^= 4u;
                            }
#endif
                            travelDirection = reflect(travelDirection,faceNormal);
                            travelOrigin = hitPosition + faceNormal*0.002;
                            accumulatedGlassOpticalDist += 0.002;
                            continue;
                        }
                        throughput *= 1.0-glassDielectricFresnel(interfaceCosine,currentIor,nextIndex);
                        travelDirection = normalize(bent);
#if defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF && ORION_GLASS_ANALYTIC_MV
                        gMvPathAnalyticValid = false;
#endif
                    }
                    if(nextProfile != mediumProfile)
                    {
                        mediumRemaining = 3.5;
                        mediumDye = vec3(-1.0);
                    }
                    if(nextProfile == 0 && extVoxelValid)
                    {
                        mediumDye = (extVoxel & VPT_STAINED_GLASS_BIT) != 0u
                            ? computeGlassBlockTransmission(glassDecodeVoxelAlbedo(extVoxel),1.0,0)
                            : vec3(1.0);
                    }
                    else if(front && int(getTransparentProfile(hitState)) == nextProfile)
                    {
                        mediumDye = computeGlassBlockTransmission(unpackAlbedoUnorm(hit.albedoPacked),1.0,nextProfile);
                    }
                    mediumProfile = nextProfile;
                    currentGlassProfile = nextProfile;
                    currentIor = nextIndex;
                    unmatchedThickness = 1.0;
#else
                // Only skip internal seams into a full contacting translucent block
                // (SectionCompilerMixin.rtx$contactMedium: tag 1..5). Glass panes, water,
                // and foliage have tag 0 (-1) and contain air gaps, so skipping their exit
                // would invert insideGlass parity on the next pane.
                const int extContactProfile =
                    extVoxelValid ? glassContactProfile(extVoxel) : -1;
                const bool extContactCandidate =
                    (extContactProfile >= 0)
#if ORION_GLASS_CAUSTICA_VOLUME
                    || (!extVoxelValid && crossesVoxelBoundary &&
                        getWaterEvent(hitState) == RT_WATER_AIR_TO_WATER &&
                        hit.hitDistance < 1.15)
#endif
                    ;
                bool nonGlassBehindGlass = false;
#if ORION_OPAQUE_VIS_FASTPATH && !defined(ORION_K2I_COMPOSE_COMPUTE)
#if ORION_GLASS_S166_OPT
                if(crossesVoxelBoundary && extContactCandidate && (!extVoxelValid || ((extVoxel & 3u) == 2u)))
#else
                if(crossesVoxelBoundary && (!extVoxelValid || ((extVoxel & 3u) == 2u)))
#endif
                {
                    rayQueryEXT nonGlassProbe;
                    rayQueryInitializeEXT(
                        nonGlassProbe,
                        topLevelAS,
                        gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT,
                        0x04u,
                        hitPosition + faceNormal * 0.004,
                        0.0005,
                        -faceNormal,
                        0.20
                    );
                    while(rayQueryProceedEXT(nonGlassProbe)) {}
                    nonGlassBehindGlass =
                        (rayQueryGetIntersectionTypeEXT(nonGlassProbe, true) !=
                         gl_RayQueryCommittedIntersectionNoneEXT);
                }
#endif
                if(!nonGlassBehindGlass && extContactCandidate)
                {
                    if(extContactProfile >= 0)
                    {
                        currentGlassProfile = extContactProfile;
                        currentIor = glassStraightGel(extContactProfile) ? 1.0 :
                            max(glassIorForProfile(extContactProfile), 1.0);
                    }
#endif
                    travelOrigin = hitPosition - faceNormal * 0.002;
                    accumulatedGlassOpticalDist += 0.002;
#if ORION_GLASS_CAUSTICA_VOLUME
#if ORION_GLASS_DIST_LOD_V3
                    if(internalGlassSkips < maxInternalGlassSkips)
#else
                    if(internalGlassSkips < 12)
#endif
                    {
                        ++internalGlassSkips;
                        --slabStep;
                    }
#endif
                    continue;
                }

#if ORION_GLASS_CAUSTICA_VOLUME
                const float maxInternalExitF = min(entryFresnel, 0.06);
#else
                const float maxInternalExitF = min(entryFresnel, 0.10);
#endif
                vec3 exitRefracted = glassStraightGel(currentGlassProfile) ? travelDirection :
                    refract(travelDirection, faceNormal, max(currentIor, 1.0));
                if(dot(exitRefracted, exitRefracted) > 1.0e-8)
                {
                    const float exitFresnel = glassStraightGel(currentGlassProfile) ? 0.0 : min(
                        clamp(
                            glassDielectricFresnel(interfaceCosine, currentIor, 1.0),
                            0.0,
                            VPT_GLASS_MAX_FRESNEL),
                        maxInternalExitF);
                    throughput *= (1.0 - exitFresnel);
                    const vec3 exitDirNorm = normalize(exitRefracted);
#if ORION_GLASS_EXIT_DIR_CLAMP
#if ORION_GLASS_PANE_EXIT_FIX
                    const float exitAlign =
                        smoothstep(0.90, 0.98, dot(exitDirNorm, viewDirection));
#if GLASS_DETAIL_ACTIVE && GLASS_EXIT_TIR
                    if(glassTirCount > 0)
                        travelDirection = exitDirNorm;
                    else
#endif
                        travelDirection = normalize(mix(
                            viewDirection,exitDirNorm,
                            exitAlign * clamp(VPT_GLASS_BENT_STRENGTH, 0.0, 1.0)));
#else
                    travelDirection = (dot(exitDirNorm, viewDirection) < 0.94)
                        ? viewDirection
                        : normalize(mix(
                            viewDirection,
                            exitDirNorm,
                            clamp(VPT_GLASS_BENT_STRENGTH, 0.0, 1.0)));
#endif
#else
                    travelDirection = normalize(mix(
                        viewDirection,
                        exitDirNorm,
                        clamp(VPT_GLASS_BENT_STRENGTH, 0.0, 1.0)));
#endif
#if GLASS_DETAIL_ACTIVE && GLASS_WALL_RAIN
                    // faceNormal points back into the glass. Evaluate rain on the
                    // actual outdoor face after skipping all internal block seams.
                    // Apply the water-air slope after the stable planar exit so
                    // droplets cannot turn a valid exit into a false TIR bounce.
                    if(rainExitPending && currentGlassProfile <= 1 && !nonGlassBehindGlass)
                    {
                        vec3 outerDrop = glassRainSlope(hitPosition,-faceNormal,
                            glassCamDist+accumulatedGlassOpticalDist);
                        float slope2 = dot(outerDrop,outerDrop);
                        if(slope2 > 1.0e-8)
                        {
                            float exitView = smoothstep(0.10,0.38,-dot(travelDirection,faceNormal));
                            travelDirection = normalize(travelDirection - outerDrop*(0.42*exitView));
                            // A faint ambient rim keeps wet edges legible against a uniform sky.
                            // Divert a small fraction of transmission, never add unlit emission.
                            float rim = min(0.052,1.35*slope2)*exitView;
                            mediumScatter += throughput*rim*getSurfaceAmbientRadiance()*
                                clamp(0.75+3.0*outerDrop.y,0.2,1.3);
                            throughput *= 1.0-rim;
                        }
                    }
#endif
#if defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF && ORION_GLASS_ANALYTIC_MV
                    if(!gMvHasExit)
                    {
                        const vec3 n2OutReal = -normalize(faceNormal);
                        gMvExitPosUnfolded = gMvUnfoldRot * hitPosition + gMvUnfoldTrans;
                        gMvExitNormalUnfolded = normalize(gMvUnfoldRot * n2OutReal);
                        gMvHasExit = true;
                    }
                    else
                    {
                        gMvPathAnalyticValid = false;
                    }
#endif
                }
                else
                {
#if GLASS_DETAIL_ACTIVE && GLASS_EXIT_TIR
                    // Reuse the normal walker. Never refund a TIR step.
#if ORION_GLASS_ANALYTIC_MV
                    if(glassTirCount < 4 && slabStep+1 < effectiveGlassMaxInterfaces)
#else
                    if(glassTirCount < 2 && slabStep+1 < effectiveGlassMaxInterfaces)
#endif
                    {
                        ++glassTirCount;
#if defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF && ORION_GLASS_ANALYTIC_MV
                        {
                            const vec3 u = normalize(faceNormal);
                            const mat3 Hm = mat3(1.0) - 2.0 * outerProduct(u, u);
                            const vec3 tm = (2.0 * dot(hitPosition, u)) * u;
                            gMvUnfoldTrans += gMvUnfoldRot * tm;
                            gMvUnfoldRot = gMvUnfoldRot * Hm;
                            if(abs(u.x) > 0.99)      gMvAxisFlipMask ^= 1u;
                            else if(abs(u.y) > 0.99) gMvAxisFlipMask ^= 2u;
                            else if(abs(u.z) > 0.99) gMvAxisFlipMask ^= 4u;
                        }
#endif
                        travelDirection = reflect(travelDirection,faceNormal);
                        travelOrigin = hitPosition+faceNormal*0.002;
                        accumulatedGlassOpticalDist += 0.002;
                        continue;
                    }
#endif
                    const float exitFresnel = min(
                        clamp(
                            glassDielectricFresnel(interfaceCosine, 1.0, currentIor),
                            0.0,
                            VPT_GLASS_MAX_FRESNEL),
                        maxInternalExitF);
                    throughput *= (1.0 - exitFresnel);
                    travelDirection = viewDirection;
#if defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF && ORION_GLASS_ANALYTIC_MV
                    gMvPathAnalyticValid = false;
#endif
                }
#if GLASS_DETAIL_ACTIVE && GLASS_WALL_RAIN
                rainExitPending = false;
#endif
                insideGlass = false;
                currentIor = 1.0;
                currentGlassProfile = 0;
#if ORION_GLASS_REMIX_PSTR_GUIDES
                if(nonGlassBehindGlass ||
                   (extVoxelValid && (((extVoxel & 3u) == 1u) || ((extVoxel & 3u) == 3u))))
                {
                    travelOrigin = hitPosition + faceNormal * 0.003;
                    nextStepSkipGlass = true;
                }
                else
                {
                    travelOrigin = hitPosition - faceNormal * 0.0005;
                    accumulatedGlassOpticalDist += 0.0005;
                }
                continue;
#endif
            }
            else
            {
#if defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF && ORION_GLASS_ANALYTIC_MV
                gMvPathAnalyticValid = false;
#endif
                const int nextGlassProfile = int(getTransparentProfile(hitState));
                const float nextIor =
                    max(glassIorForProfile(nextGlassProfile), 1.0);
                const float nextEntryFresnel = min(
                    clamp(
                        glassDielectricFresnel(interfaceCosine, 1.0, nextIor),
                        0.0,
                        VPT_GLASS_MAX_FRESNEL),
#if ORION_GLASS_CAUSTICA_VOLUME
                    0.04
#else
                    0.06
#endif
                );
                const vec3 rawFaceTint =
                    clamp(unpackAlbedoUnorm(hit.albedoPacked), vec3(0.0), vec3(1.0));
#if GLASS_MEDIA_ACTIVE
                mediumProfile = nextGlassProfile;
                if(glassUsesVolume(mediumProfile))
                {
                    mediumDye = isClearGlassHit(hitState) ? vec3(1.0) :
                        computeGlassBlockTransmission(rawFaceTint,1.0,mediumProfile);
                    mediumRemaining = 3.5;
                    unmatchedThickness = glassSlabThicknessFromFace(hitPosition,faceNormal);
                    throughput *= 1.0-nextEntryFresnel;
                }
                else
#endif
                {
#if ORION_GLASS_CAUSTICA_VOLUME
                    const float stackDyeExp = (slabStep <= 2)
                        ? (GI_GLASS_DYE_STRENGTH * 0.25)
                        : (GI_GLASS_DYE_STRENGTH * 0.10);
                    const vec3 faceTint = isClearGlassHit(hitState)
                        ? vec3(1.0)
                        : pow(max(rawFaceTint, vec3(0.08)), vec3(stackDyeExp));
#else
                    const vec3 faceTint =
                        pow(rawFaceTint, vec3(GI_GLASS_DYE_STRENGTH * 0.45));
#endif
                    throughput *= (1.0 - nextEntryFresnel) * faceTint;
                }
#if VPT_GLASS_TRANSMIT_BENT
                if(!glassStraightGel(nextGlassProfile))
                {
                    const vec3 nextBent = refract(
                        viewDirection,
                        faceNormal,
                        1.0 / max(nextIor, 1.0e-6));
                    if(dot(nextBent, nextBent) > 1.0e-8)
                    {
                        travelDirection = normalize(mix(
                            viewDirection,
                            normalize(nextBent),
                            clamp(VPT_GLASS_BENT_STRENGTH, 0.0, 1.0)));
                    }
                }
#endif
                insideGlass = true;
                currentIor = glassStraightGel(nextGlassProfile) ? 1.0 : nextIor;
                currentGlassProfile = nextGlassProfile;
            }
#else
            if(insideGlass)
            {
                // Exit face (glass -> air): restore air-side ray direction via Snell
                // and apply exit Fresnel without multiplying tint a second time.
                vec3 exitRefracted =
                    refract(travelDirection, faceNormal, max(currentIor, 1.0));
                if(dot(exitRefracted, exitRefracted) > 1.0e-8)
                {
                    const float exitFresnel = min(
                        clamp(
                            glassDielectricFresnel(interfaceCosine, currentIor, 1.0),
                            0.0,
                            VPT_GLASS_MAX_FRESNEL),
                        entryFresnel);
                    throughput *= (1.0 - exitFresnel);
                    travelDirection = normalize(mix(
                        viewDirection,
                        normalize(exitRefracted),
                        clamp(VPT_GLASS_BENT_STRENGTH, 0.0, 1.0)));
                }
                else
                {
                    // Guard against TIR blackouts on perpendicular block corners.
                    const float exitFresnel = min(
                        clamp(
                            glassDielectricFresnel(interfaceCosine, 1.0, currentIor),
                            0.0,
                            VPT_GLASS_MAX_FRESNEL),
                        entryFresnel);
                    throughput *= (1.0 - exitFresnel);
                    travelDirection = viewDirection;
                }
                insideGlass = false;
                currentIor = 1.0;
#if ORION_GLASS_REMIX_PSTR_GUIDES
                {
                    uint extVoxel = 0u;
                    if(vptReadSourceVoxel(ivec3(floor(hitPosition - faceNormal * 0.05)), extVoxel) &&
                       ((extVoxel & 3u) == 1u))
                    {
                        // Exit face is coplanar with an opaque ground/wall block: step slightly
                        // inward and trace opaque-only (mask 0x04) to hit the solid face instead
                        // of tunneling through it into blue sky.
                        travelOrigin = hitPosition + faceNormal * 0.004;
                        nextStepSkipGlass = true;
                    }
                    else
                    {
                        travelOrigin = hitPosition - faceNormal * 0.002;
                        accumulatedGlassOpticalDist += 0.002;
                    }
                }
                continue;
#endif
            }
            else
            {
                // Entry face of a subsequent glass block (air -> glass).
                const float nextIor =
                    max(glassIorForProfile(int(getTransparentProfile(hitState))), 1.0);
                const float nextEntryFresnel = clamp(
                    glassDielectricFresnel(interfaceCosine, 1.0, nextIor),
                    0.0,
                    VPT_GLASS_MAX_FRESNEL);
                const vec3 faceTint =
                    clamp(unpackAlbedoUnorm(hit.albedoPacked), vec3(0.0), vec3(1.0));
                throughput *= (1.0 - nextEntryFresnel) * faceTint;
#if VPT_GLASS_TRANSMIT_BENT
                {
                    const vec3 nextBent = refract(
                        travelDirection,
                        faceNormal,
                        1.0 / max(nextIor, 1.0e-6));
                    if(dot(nextBent, nextBent) > 1.0e-8)
                    {
                        travelDirection = normalize(mix(
                            travelDirection,
                            normalize(nextBent),
                            clamp(VPT_GLASS_BENT_STRENGTH, 0.0, 1.0)));
                    }
                }
#endif
                insideGlass = true;
                currentIor = nextIor;
            }
#endif
            travelOrigin = hitPosition - faceNormal * 0.002;
            accumulatedGlassOpticalDist += 0.002;
            continue;
#else
            // 进入面 / 出射面：镜像后 faceNormal 恒与行进方向相反，翻面之前先记
            // 原始朝向。进入面（外法线与行进方向相反）= dot < 0。
            // 真实遍历下一块玻璃板会被命中两次（进 + 出），染色只在**进入**付一次
            // （参考实现 thinTransmissionColor 也是单次 sheet 染色）。
            const bool enteringGlassFace = dot(faceNormal, travelDirection) < 0.0;
            if(dot(faceNormal, travelDirection) > 0.0)
            {
                faceNormal = -faceNormal;
            }

            const float nextIor =
                max(glassIorForProfile(int(getTransparentProfile(hitState))), 1.0);
            const float interfaceCosine =
                clamp(dot(-travelDirection, faceNormal), 1.0e-4, 1.0);
            const float interfaceFresnel =
                glassDielectricFresnel(interfaceCosine, 1.0, nextIor);
            const vec3 faceTint =
                clamp(unpackAlbedoUnorm(hit.albedoPacked), vec3(0.0), vec3(1.0));

            // 下一块板：同样只付一次 (1-F)·tint，然后按同一套平行板位移穿过它。
#if VPT_GLASS_TRANSMIT_BENT
            // 弯折档：视线已在入射界面弯过一次，后续界面**不再**二次弯折——
            // 每面各弯一次会在穿过几层玻璃后把视线折进面内。只保留
            // Fresnel/染色与薄壁位移。
            vec3 insideDirection = travelDirection;
#else
            vec3 insideDirection = refract(
                travelDirection,
                faceNormal,
                1.0 / max(nextIor, 1.0e-6));
            if(dot(insideDirection, insideDirection) < 1.0e-8)
            {
                insideDirection = travelDirection;
            }
            insideDirection = normalize(insideDirection);
#endif
            const float insideCosine =
                clamp(dot(insideDirection, -faceNormal), 0.05, 1.0);
            const float slabThickness = clamp(
                glassSlabThicknessFromFace(hitPosition, faceNormal),
                0.01,
                2.0);

            // 染色只在进入面付一次；出射面只付 Fresnel。
            throughput *= (1.0 - interfaceFresnel) *
                (enteringGlassFace ? faceTint : vec3(1.0));
#if VPT_GLASS_REAL_TRAVERSAL
            // 真实遍历：不位移。起点 = 真实命中点，沿"离开该面"的方向推 ε
            // （faceNormal 已翻成逆着行进方向 ⇒ 出射侧是 -faceNormal）。
            travelOrigin = hitPosition - faceNormal * 0.002;
            continue;
#endif
            // 2026-11-12：清玻璃（profile 0）零厚度 —— 后续界面与入射界面同口径，
            // 不做折射位移、不做格夹取。出射面正落在格边界上，floor(hitPos - N*0.02)
            // 的夹取区间会把续射线起点推回玻璃格内（掠射可达整格）⇒ 起点逐像素跳变
            // ⇒ 块尺度亮带、云团上的直线切口、共面跳过循环耗尽在板数预算上。
            // 2026-11-13（用户要求 VPT_GLASS_CLEAR_REFRACTION=1）：清玻璃后续界面
            // 也走与致密介质相同的限位移路径（laterTravel 同样被 min(...,0.03) 钳住）。
            // 伪影回归时的回退：-DVPT_GLASS_CLEAR_REFRACTION=0。
#if !VPT_GLASS_CLEAR_REFRACTION
            if(int(getTransparentProfile(hitState)) == 0)
            {
                travelOrigin = hitPosition + travelDirection * 0.03;
                continue;
            }
#endif
            // 2026-11-09：第二个及以后的界面也必须限位移！
            // 这里原本用几何反推的板厚 + cos 下限 0.05，
            // 掠射时位移 = 1.0 / 0.05 = **20 格** ⇒ 起点直接跳到远处，
            // 中间的墙全被跳过 ⇒ “透视到远处矿洞”。
            const float laterTravel = min(slabThickness / insideCosine, 0.15);
#if VPT_GLASS_CLEAR_NO_CLAMP
            if(int(getTransparentProfile(hitState)) == 0)
            {
                // profile 0：不夹取（见 VPT_GLASS_CLEAR_NO_CLAMP 处的记载）。
                travelOrigin = hitPosition + insideDirection * laterTravel;
            }
            else
#endif
            {
                const ivec3 laterCell =
                    ivec3(floor(hitPosition - faceNormal * 0.02));
                travelOrigin = clamp(
                    hitPosition + insideDirection * laterTravel,
                    vec3(laterCell) + vec3(0.002),
                    vec3(laterCell) + vec3(0.998));
            }
#if VPT_GLASS_CLAMP_SLAB_EXIT
            {
                const vec3 hitCell = floor(hitPosition);
                travelOrigin = clamp(
                    travelOrigin,
                    hitCell + vec3(0.001),
                    hitCell + vec3(0.999));
            }
#endif
            continue;
#endif
        }

#if defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF
        // Caustica Build->Fill: Any non-glass hit (opaque, OMM, entity, or water) hands
        // its exact 5-tuple identity to K2 main pipeline via GlassHandoffSSBO + PTLandingSSBO.
        payload.state = makeTraceState(RT_PURPOSE_PRIMARY_SKY) | RT_STATE_EXACT_RECEIVER_BIT;
        const vec3 handoffSurfaceRefl =
            reflectionRadiance * slabReflection + sunSpecularGlint + guideExit;
        g_glassHandoffActive = true;
        g_glassHandoffOrigin = travelOrigin;
        g_glassHandoffDir = travelDirection;
        g_glassHandoffOpticalDist = glassCamDist + accumulatedGlassOpticalDist;
        g_glassHandoffCamDist = glassCamDist;
        g_glassHandoffReflection = handoffSurfaceRefl;
#if GLASS_MEDIA_ACTIVE || GLASS_DETAIL_ACTIVE
        g_glassHandoffReflection += mediumScatter;
#endif
        g_glassHandoffThroughput = throughput;
        g_glassHandoffFresnel = rrGlassPaneFresnel;
        g_glassHandoffReflDist = rrGlassReflectionHitDistance;
#if ORION_GLASS_ANALYTIC_MV
        {
            g_glassHandoffFlags = glassUseReflectedGuides(
                transparentProfile, entryFresnel, throughput, handoffSurfaceRefl) ? 1u : 0u;
            g_glassMvHasExit = gMvHasExit;
#if !defined(ORION_K2_TRANSPORT) && ORION_GLASS_TWO_INTERFACE_REFRACT
            g_glassMvPathAnalyticValid = gMvPathAnalyticValid && !insideGlass;
#else
            g_glassMvPathAnalyticValid = false;
#endif
            g_glassMvExitPosUnfolded = gMvExitPosUnfolded;
            g_glassMvExitNormalUnfolded = gMvExitNormalUnfolded;
            g_glassMvBgPosUnfolded = gMvUnfoldRot * hitPosition + gMvUnfoldTrans;
            g_glassMvBgHitFinite = true;
            g_glassMvAxisFlipMask = gMvAxisFlipMask & 7u;
        }
#else
        g_glassHandoffFlags = (entryFresnel >= 0.50) ? 1u : 0u;
#endif
#if GLASS_DETAIL_ACTIVE
        g_glassHandoffFlags |= glassOpticalFlags(entryNormal,transparentProfile,
            glassRoughness,entryCosine,glassBodyLength,detailDist);
#endif
#if GLASS_PROFILE_DIAG
        g_glassHandoffReflection = glassProfileColor(transparentProfile, profileEvents, throughput,
            mediumScatter, handoffSurfaceRefl);
        g_glassHandoffThroughput = vec3(0.0);
        g_glassHandoffFlags &= 1u; // no optical filter on diagnostic colors
        return g_glassHandoffReflection;
#else
        return handoffSurfaceRefl;
#endif
#endif
#if !(ORION_K1_GLASS_DEAD_STRIP_OPT && defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF)

        if(hitClass == RT_HIT_WATER)
        {
            // 玻璃后面还有水：交还给水体走查（含 FFT 波面、水面菲涅尔反射、太阳高光与 WATER_VOLUME_INSCATTER_V2）。
            const vec3 waterGeoNormalRaw = normalize(hit.normal);
            const vec3 waterGeoN = (dot(waterGeoNormalRaw, travelDirection) > 0.0)
                ? -waterGeoNormalRaw
                : waterGeoNormalRaw;
            const bool exitingWater =
                getWaterEvent(hitState) == RT_WATER_WATER_TO_AIR;
            const bool directGlassWaterWall =
                (abs(waterGeoN.y) <= 0.5) && (hit.hitDistance < 0.03);
            const vec3 waterSurfaceN = (!exitingWater && !directGlassWaterWall)
                ? evaluateGlassWaterWaveNormal(hitPosition, waterGeoNormalRaw, travelDirection)
                : waterGeoN;
            vec3 waterDirection = refract(
                travelDirection,
                waterSurfaceN,
                exitingWater ? 1.33 : (1.0 / 1.33));
            const bool totalInternalReflection =
                dot(waterDirection, waterDirection) < 1.0e-6;
            if(totalInternalReflection)
            {
                waterDirection = reflect(travelDirection, waterSurfaceN);
            }
#ifdef ORION_K1_GLASS_ONLY
            const float WATER_F0_LOCAL = 0.0200593;
            const float waterCos = clamp(dot(-travelDirection, waterSurfaceN), 0.0, 1.0);
            const float wFx = 1.0 - waterCos;
            const float wFx2 = wFx * wFx;
            const float waterF = (!exitingWater && !directGlassWaterWall)
                ? clamp(WATER_F0_LOCAL + (1.0 - WATER_F0_LOCAL) * (wFx2 * wFx2 * wFx), 0.02, 1.0)
                : (totalInternalReflection ? 1.0 : 0.0);

            float waterSunVis = 1.0;
            float waterSkyOpen = 1.0;
#if ORION_OPAQUE_VIS_FASTPATH && !defined(ORION_K2I_COMPOSE_COMPUTE)
            if(sunDirection.y > 0.02)
            {
                rayQueryEXT wSunQ;
                rayQueryInitializeEXT(
                    wSunQ,
                    topLevelAS,
                    gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT,
                    0x04u,
                    hitPosition + waterGeoN * 0.03,
                    0.02,
                    sunDirection,
                    96.0
                );
                while(rayQueryProceedEXT(wSunQ)) {}
                if(rayQueryGetIntersectionTypeEXT(wSunQ, true) !=
                   gl_RayQueryCommittedIntersectionNoneEXT)
                {
                    waterSunVis = 0.0;
                }
            }
            {
                rayQueryEXT wSkyQ;
                rayQueryInitializeEXT(
                    wSkyQ,
                    topLevelAS,
                    gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT,
                    0x04u,
                    hitPosition + waterGeoN * 0.03,
                    0.02,
                    vec3(0.0, 1.0, 0.0),
                    48.0
                );
                while(rayQueryProceedEXT(wSkyQ)) {}
                if(rayQueryGetIntersectionTypeEXT(wSkyQ, true) !=
                   gl_RayQueryCommittedIntersectionNoneEXT)
                {
                    waterSkyOpen = 0.0;
                }
            }
#endif

            vec3 waterReflRad = vec3(0.0);
            if(!exitingWater && !directGlassWaterWall)
            {
                vec3 rawWaterReflDir = reflect(travelDirection, waterSurfaceN);
                if(abs(waterGeoN.y) > 0.5)
                {
                    const float reflDotGeo = dot(rawWaterReflDir, waterGeoN);
                    if(reflDotGeo < 0.15)
                    {
                        const float safeDot = sqrt(reflDotGeo * reflDotGeo + 0.018 * 0.018);
                        rawWaterReflDir += (safeDot - reflDotGeo) * waterGeoN;
                    }
                }
                const vec3 waterReflDir = normalize(rawWaterReflDir);
#if ORION_GLASS_DIST_LOD_R10
                if(glassCamDist < 48.0)
#else
                if(glassCamDist < 96.0)
#endif
                {
                    hit.hitDistance = 1.0;
                    hit.albedoPacked = packAlbedoUnorm(vec3(1.0));
                    hit.state = makeTraceState(RT_PURPOSE_FULL) |
                        RT_STATE_GI_NO_POM_BIT;
                    #ifdef ORION_RT_STAGE_COUNTERS
                    rtCntRayIssued();
                    #endif
                    const float gwReflTMax = overworldRayBoundTMax(
                        hitPosition + waterGeoN * 0.015, waterReflDir, 10000.0);
                    traceRayEXT(
                        topLevelAS,
                        secondaryTraverseFlags(),
                        0xcfu,
                        0, 0, 0,
                        hitPosition + waterGeoN * 0.015,
                        0.01,
                        waterReflDir,
                        gwReflTMax,
                        0
                    );
                    if(hit.hitDistance < 0.0)
                    {
                        waterReflRad = unpackAlbedoUnorm(hit.albedoPacked);
                    }
                    else
                    {
                        const vec3 reflPos = hitPosition + waterGeoN * 0.015 + waterReflDir * hit.hitDistance;
                        const vec3 reflN = normalize(hit.normal);
                        const vec3 reflAlbedo = unpackAlbedoUnorm(hit.albedoPacked);
                        waterReflRad =
                            evaluateOpaqueSurfaceRadianceInMedium(
                                reflPos, reflN, -waterReflDir, reflAlbedo,
                                max(hit.roughness, 0.05), hit.f0Metal,
                                hit.emission, hit.pomSelfShadow, sunDirection, false) +
                            evaluateVPTExactFaceDirectLighting(reflPos, reflN, reflAlbedo) +
                            reflAlbedo * evaluateDeterministicIndirectAmbient(reflN, waterSkyOpen) *
                                mix(0.15, 1.0, waterSkyOpen);
                    }
                }
                else
                {
                    waterReflRad = samplePhysicalClearSkyForAerialPerspective(
                        normalize(vec3(waterReflDir.x, max(waterReflDir.y, 0.02), waterReflDir.z))) *
                        waterSkyOpen;
                }
            }

            const vec3 waterSunGlint = (!exitingWater && !directGlassWaterWall)
                ? evaluatePrimaryWaterSunLighting(
                      hitPosition,
                      waterSurfaceN,
                      -travelDirection,
                      sunDirection,
                      vec3(waterSunVis))
                : vec3(0.0);

            const float waterEntryBias = (abs(waterGeoN.y) <= 0.5) ? 0.003 : 0.015;
            vec3 gwOrigin = exitingWater
                ? (hitPosition + waterDirection * 0.002)
                : (hitPosition - waterGeoN * waterEntryBias);
            vec3 gwDir = normalize(waterDirection);
            bool gwInside = totalInternalReflection ? exitingWater : !exitingWater;
            float gwPathLen = 0.0;
            vec3 gwThroughput = vec3(1.0);
            vec3 gwInscatter = vec3(0.0);
            vec3 waterRadiance = vec3(0.0);
            bool gwDone = false;
            const int glassWaterMaxSteps =
                (cam.frameCount != 0xFFFFFFFFu) ? 2 : 0;

            for(int gwStep = 0; gwStep < glassWaterMaxSteps; ++gwStep)
            {
                hit.hitDistance = 1.0;
                hit.albedoPacked = packAlbedoUnorm(vec3(1.0));
                hit.state = makeTraceState(gwInside ? RT_PURPOSE_WATER_MEDIUM : RT_PURPOSE_FULL) |
                    RT_STATE_GI_SKIP_CLOUDS_BIT |
                    RT_STATE_GI_NO_POM_BIT |
                    (gwInside ? 0u : RT_STATE_EXACT_RECEIVER_BIT);
                const float gwStepTMax = overworldRayBoundTMax(gwOrigin, gwDir, 10000.0);
#if ORION_GLASS_S161_OPT
                const uint gwSerHint =
                    (uint(gwStep > 0) << 3u) |
                    (gwDir.x >= 0.0 ? 1u : 0u) |
                    (gwDir.y >= 0.0 ? 2u : 0u) |
                    (gwDir.z >= 0.0 ? 4u : 0u);
#else
                const uint gwSerHint = uint(gwStep);
#endif
#if defined(RT_ENABLE_SER) && ORION_SER_FUSED_ONLY
                serTraceRay(
                    gwOrigin, 0.01, gwDir, gwStepTMax,
                    secondaryTraverseFlags(), 0xcdu, gwSerHint);
#else
#ifdef RT_ENABLE_SER
                if(cam.perfSerAb.z != 0u)
                {
                    serTraceRay(
                        gwOrigin, 0.01, gwDir, gwStepTMax,
                        secondaryTraverseFlags(), 0xcdu, gwSerHint);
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
                        0xcdu,
                        0, 0, 0,
                        gwOrigin, 0.01, gwDir, gwStepTMax, 0);
                }
#endif

                if(hit.hitDistance < 0.0)
                {
                    waterRadiance = gwInscatter + gwThroughput * unpackAlbedoUnorm(hit.albedoPacked);
                    transmissionInfo.waterPathLength = gwInside ? max(gwPathLen, 60.0) : max(gwPathLen, 0.0);
                    transmissionInfo.reachedUnderwaterReceiver = 0.0;
                    gwDone = true;
                    break;
                }

                const float segDist = hit.hitDistance;
                const vec3 segPos = gwOrigin + gwDir * segDist;
                if(gwInside)
                {
                    gwPathLen += segDist;
                    const vec3 wSigmaA = waterAbsorptionColorAt(segPos.xz) * 1.35;
                    const vec3 wSigmaS = waterScatterColorAt(segPos.xz) * waterScatteringAmount() * 0.35;
                    const vec3 wSigmaT = wSigmaA + wSigmaS;
                    const vec3 wAbs = exp(-wSigmaT * segDist);
                    const vec3 wSingleScat = wSigmaS / max(wSigmaT, vec3(1.0e-5));
                    const vec3 wSkyLightDir = getTimeDrivenSkyLightDirection();
                    const float wMuV = max(abs(gwDir.y), 0.15);
                    const float wSinAirSq = max(0.0, 1.0 - wSkyLightDir.y * wSkyLightDir.y);
                    const float wMuS = sqrt(max(1.0 - wSinAirSq / (1.33 * 1.33), 0.16));
                    const float wKDepth = 1.0 + wMuV / wMuS;
                    const float wScatCos = dot(gwDir, wSkyLightDir);
                    const float wPhase = mix(min(underwaterHGPhase(wScatCos, 0.6), 1.4), 0.25, 0.45);
                    const float wEntryCos = clamp(wSkyLightDir.y, 0.0, 1.0);
                    const float wEntryOmc = 1.0 - wEntryCos;
                    const float wEntryOmc2 = wEntryOmc * wEntryOmc;
                    const float wEntryF = WATER_F0_LOCAL +
                        (1.0 - WATER_F0_LOCAL) * (wEntryOmc2 * wEntryOmc2 * wEntryOmc);
                    const vec3 wDirectInt = (vec3(1.0) - exp(-wSigmaT * (wKDepth * segDist))) / wKDepth;
                    const vec3 wDirectScat =
                        getTimeDrivenSkyLightColor() * 3.2 * getTimeDrivenSkyLightRadianceScale() *
                        (1.0 - wEntryF) * waterSunVis * wSingleScat * wPhase * wDirectInt;
                    const vec3 wZenith =
                        samplePhysicalClearSkyForAerialPerspective(vec3(0.0, 1.0, 0.0));
                    const vec3 wAmbScat =
                        wZenith * 0.22 * waterSkyOpen * wSingleScat * (vec3(1.0) - wAbs);
                    gwInscatter += gwThroughput * (wDirectScat + wAmbScat);
                    gwThroughput *= wAbs;
                }

                const float segMat = getLegacyMaterialId(hit.state);
                if(segMat <= 0.5)
                {
                    const vec3 uwNormal = normalize(hit.normal);
                    const vec3 uwAlbedo = unpackAlbedoUnorm(hit.albedoPacked);
                    const float uwCamDist = length(segPos - cam.viewInverse[3].xyz);
                    const vec3 uwSurface =
                        evaluateOpaqueSurfaceRadianceInMedium(
                            segPos, uwNormal, -gwDir, uwAlbedo,
                            max(hit.roughness, 0.05), hit.f0Metal,
                            hit.emission + evaluateVLIEmitterRadianceAtHit(segPos, uwNormal, uwAlbedo),
                            hit.pomSelfShadow, sunDirection, gwInside) +
                        evaluateVPTExactFaceDirectLighting(segPos, uwNormal, uwAlbedo) +
                        evaluateDynamicLightDeterministicDirect(segPos, uwNormal, uwAlbedo, uwCamDist) +
                        uwAlbedo * evaluateDeterministicIndirectAmbient(uwNormal, waterSkyOpen) *
                            mix(0.15, 1.0, waterSkyOpen);
                    waterRadiance = gwInscatter + gwThroughput * uwSurface;
                    transmissionInfo.waterPathLength = max(gwPathLen, 0.0);
                    transmissionInfo.receiverWorldPos = segPos;
                    transmissionInfo.receiverNormal = uwNormal;
                    transmissionInfo.receiverViewDirection = -gwDir;
                    transmissionInfo.receiverAlbedo = uwAlbedo;
                    transmissionInfo.receiverRoughness = hit.roughness;
                    transmissionInfo.receiverF0Metal = hit.f0Metal;
                    transmissionInfo.reachedUnderwaterReceiver = 1.0;
                    transmissionInfo.waterSunVisibility = waterSunVis;
                    transmissionInfo.receiverSelfEmissionRadiance = vec3(0.0);
                    gwDone = true;
                    break;
                }
                else if(segMat < 2.5)
                {
                    if(gwInside)
                    {
                        vec3 wExitN = normalize(hit.normal);
                        if(dot(wExitN, gwDir) > 0.0)
                        {
                            wExitN = -wExitN;
                        }
                        vec3 wExitDir = refract(gwDir, wExitN, 1.33);
                        if(dot(wExitDir, wExitDir) < 1.0e-6)
                        {
                            wExitDir = gwDir;
                        }
                        gwDir = normalize(wExitDir);
                        gwInside = false;
                        gwOrigin = segPos - wExitN * 0.004;
                    }
                    else
                    {
                        gwInside = true;
                        gwOrigin = segPos + gwDir * 0.004;
                    }
                    continue;
                }
                else
                {
                    gwThroughput *= clamp(unpackAlbedoUnorm(hit.albedoPacked), vec3(0.0), vec3(1.0));
                    gwOrigin = segPos + gwDir * 0.004;
                    continue;
                }
            }
            if(!gwDone)
            {
                waterRadiance = gwInscatter + gwThroughput *
                    evaluateDeterministicIndirectAmbient(-gwDir, waterSkyOpen) *
                    mix(0.15, 1.0, waterSkyOpen);
            }
            rrGlassPaneTransmissionFilter = clamp(throughput, vec3(0.0), vec3(1.0));
#if GI_GLASS_DOMINANT_GUIDE
            glassLobeTransmissionWeight = rrGlassPaneTransmissionFilter;
#endif
            const vec3 combinedWaterRadiance = (!exitingWater && !directGlassWaterWall)
                ? (mix(waterRadiance, waterReflRad, waterF) + waterSunGlint)
                : waterRadiance;
            transmittedRadiance += throughput * combinedWaterRadiance;
            reachedEndpoint = true;
            break;
#else
            WaterTransmissionInfo waterInfo;
            const vec3 waterRadiance = tracePrimaryTransparentRadiance(
                hitPosition + waterDirection * 0.001,
                waterDirection,
                totalInternalReflection ? exitingWater : !exitingWater,
                sunDirection,
                false,
                0.0,
                historyKeyPosition,
                false,
                // 2026-11-16：透射瓣（行为与旧档逐位一致）。
                false,
                waterInfo);
            transmittedRadiance += throughput * waterRadiance;
            transmissionInfo = waterInfo;
            reachedEndpoint = true;
            break;
#endif
        }

        // 不透明接收面：离开 slab 循环后再着色，压低循环体跨 traceRayEXT 寄存器生命周期。
        opqHitPos = hitPosition;
        opqHitNormal = normalize(hit.normal);
        opqHitAlbedo = unpackAlbedoUnorm(hit.albedoPacked);
        opqHitRoughness = hit.roughness;
        opqHitF0Metal = hit.f0Metal;
        opqHitEmission = hit.emission;
        opqHitPomSelfShadow = hit.pomSelfShadow;
        hitOpaqueReceiver = true;
        reachedEndpoint = true;
        break;
#endif
    }

#if ORION_GLASS_CLUSTER_BLACK_FIX
    if(!reachedEndpoint && max(throughput.r, max(throughput.g, throughput.b)) > 1.0e-5)
    {
#if !defined(ORION_K2_TRANSPORT) && ORION_GLASS_TWO_INTERFACE_REFRACT
        const vec3 fallbackDir = (insideGlass || dot(travelDirection, viewDirection) < 0.94)
            ? viewDirection
            : travelDirection;
#else
        const vec3 fallbackDir = travelDirection;
#endif
        hit.hitDistance = 1.0;
        hit.albedoPacked = packAlbedoUnorm(vec3(1.0));
        hit.state = makeTraceState(RT_PURPOSE_FULL) |
            RT_STATE_GI_NO_POM_BIT |
            RT_STATE_GI_SKIP_CLOUDS_BIT |
            RT_STATE_EXACT_RECEIVER_BIT;
#else
    if(!reachedEndpoint && max(throughput.r, max(throughput.g, throughput.b)) > 1.0e-4)
    {
#if !defined(ORION_K2_TRANSPORT) && ORION_GLASS_TWO_INTERFACE_REFRACT
        const vec3 fallbackDir = insideGlass ? viewDirection : travelDirection;
#else
        const vec3 fallbackDir = travelDirection;
#endif
        hit.hitDistance = 1.0;
        hit.albedoPacked = packAlbedoUnorm(vec3(1.0));
        hit.state = makeTraceState(RT_PURPOSE_FULL) |
            RT_STATE_GI_NO_POM_BIT |
            RT_STATE_GI_SKIP_CLOUDS_BIT |
            RT_STATE_EXACT_RECEIVER_BIT;
#endif
        // Both escape variants trace SBT offset 5 and pass the endpoint to K2.
        // Request hit identity, and suppress screen-space MV writes from compact K1.
#if defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF
        hit.state |= RT_STATE_K1_LANDING_BIT | RT_STATE_GLASS_HANDOFF_BIT;
#endif
        const float fbGlassTMax = overworldRayBoundTMax(travelOrigin, fallbackDir, 10000.0);
#if ORION_GLASS_S166_OPT && defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF && defined(RT_ENABLE_SER) && ORION_GLASS_TRANSMIT_SER_OPT
        const uint fbGlassSerHint =
            (1u << 3u) |
            (fallbackDir.x >= 0.0 ? 1u : 0u) |
            (fallbackDir.y >= 0.0 ? 2u : 0u) |
            (fallbackDir.z >= 0.0 ? 4u : 0u);
#if ORION_SER_FUSED_ONLY
        serTraceRayOffset(
            travelOrigin,
            0.002,
            fallbackDir,
            fbGlassTMax,
            gl_RayFlagsNoneEXT,
            0x04u,
            fbGlassSerHint,
            5u
        );
#else
        if(cam.perfSerAb.z != 0u)
        {
            serTraceRayOffset(
                travelOrigin,
                0.002,
                fallbackDir,
                fbGlassTMax,
                gl_RayFlagsNoneEXT,
                0x04u,
                fbGlassSerHint,
                5u
            );
        }
        else
        {
            #ifdef ORION_RT_STAGE_COUNTERS
            rtCntRayIssued();
            #endif
            traceRayEXT(
                topLevelAS,
                gl_RayFlagsNoneEXT,
                0x04u,
                5u,
                0,
                0,
                travelOrigin,
                0.002,
                fallbackDir,
                fbGlassTMax,
                0
            );
        }
#endif
#else
        #ifdef ORION_RT_STAGE_COUNTERS
        rtCntRayIssued();
        #endif
        traceRayEXT(
            topLevelAS,
            gl_RayFlagsNoneEXT,
            0x04u,
#if defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF
            5u,
#else
            0,
#endif
            0,
            0,
            travelOrigin,
            0.002,
            fallbackDir,
            fbGlassTMax,
            0
        );
#endif
        if(hit.hitDistance < 0.0)
        {
            transmittedRadiance += throughput * glassTransmissionMiss(
                travelOrigin, fallbackDir, sunDirection, fbGlassTMax,
                unpackAlbedoUnorm(hit.albedoPacked));
#if !defined(ORION_K2_TRANSPORT) && ORION_GLASS_TWO_INTERFACE_REFRACT
            rrGlassPaneTransmissionFilter = clamp(throughput, vec3(0.0), vec3(1.0));
#if GI_GLASS_DOMINANT_GUIDE
            glassLobeTransmissionWeight = rrGlassPaneTransmissionFilter;
#endif
#endif
            reachedEndpoint = true;
        }
#if defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF
        else
        {
            payload.state = makeTraceState(RT_PURPOSE_PRIMARY_SKY) | RT_STATE_EXACT_RECEIVER_BIT;
            const vec3 handoffSurfaceRefl =
                reflectionRadiance * slabReflection + sunSpecularGlint + guideExit;
            g_glassHandoffActive = true;
            g_glassHandoffOrigin = travelOrigin;
            g_glassHandoffDir = fallbackDir;
#if ORION_GLASS_ANALYTIC_MV && !defined(ORION_K2_TRANSPORT) && ORION_GLASS_TWO_INTERFACE_REFRACT
            g_glassHandoffOpticalDist = glassCamDist + accumulatedGlassOpticalDist +
                (insideGlass ? (hit.hitDistance / max(currentIor, 1.0)) : hit.hitDistance);
#else
            g_glassHandoffOpticalDist = glassCamDist + accumulatedGlassOpticalDist + hit.hitDistance;
#endif
            g_glassHandoffCamDist = glassCamDist;
            g_glassHandoffReflection = handoffSurfaceRefl;
#if GLASS_MEDIA_ACTIVE || GLASS_DETAIL_ACTIVE
            g_glassHandoffReflection += mediumScatter;
#endif
            g_glassHandoffThroughput = throughput;
            g_glassHandoffFresnel = rrGlassPaneFresnel;
            g_glassHandoffReflDist = rrGlassReflectionHitDistance;
#if ORION_GLASS_ANALYTIC_MV
            {
                g_glassHandoffFlags = glassUseReflectedGuides(
                    transparentProfile, entryFresnel, throughput, handoffSurfaceRefl) ? 1u : 0u;
                g_glassMvHasExit = gMvHasExit;
                g_glassMvPathAnalyticValid = false;
                g_glassMvExitPosUnfolded = gMvExitPosUnfolded;
                g_glassMvExitNormalUnfolded = gMvExitNormalUnfolded;
                g_glassMvBgPosUnfolded = gMvUnfoldRot * (travelOrigin + fallbackDir * hit.hitDistance) + gMvUnfoldTrans;
                g_glassMvBgHitFinite = true;
                g_glassMvAxisFlipMask = gMvAxisFlipMask & 7u;
            }
#else
            g_glassHandoffFlags = (entryFresnel >= 0.50) ? 1u : 0u;
#endif
#if GLASS_DETAIL_ACTIVE
            g_glassHandoffFlags |= glassOpticalFlags(entryNormal,transparentProfile,
                glassRoughness,entryCosine,glassBodyLength,detailDist);
#endif
#if GLASS_PROFILE_DIAG
            g_glassHandoffReflection = glassProfileColor(transparentProfile, profileEvents, throughput,
                mediumScatter, handoffSurfaceRefl);
            g_glassHandoffThroughput = vec3(0.0);
            g_glassHandoffFlags &= 1u; // no optical filter on diagnostic colors
            return g_glassHandoffReflection;
#else
            return handoffSurfaceRefl;
#endif
        }
#else
        else if(getHitClass(hit.state) == RT_HIT_WATER)
        {
#if ORION_GLASS_CAUSTICA_VOLUME
            const vec3 waterHitPos = travelOrigin + fallbackDir * hit.hitDistance;
            const vec3 waterHitN =
                evaluateGlassWaterWaveNormal(waterHitPos, hit.normal, fallbackDir);
            const float waterHitCos = clamp(-dot(fallbackDir, waterHitN), 0.0, 1.0);
            const float waterHitF = fresnelSchlickScalar(waterHitCos, 0.02);
            const vec3 waterHitReflDir = normalize(reflect(fallbackDir, waterHitN));
            const vec3 waterHitSky = mix(
                waterScatterColorAt(waterHitPos.xz) * getSurfaceAmbientRadiance() * 0.6,
                samplePhysicalClearSkyForAerialPerspective(waterHitReflDir),
                smoothstep(-0.05, 0.25, waterHitReflDir.y)
            );
            const vec3 waterHitBase =
                unpackAlbedoUnorm(hit.albedoPacked) *
                evaluateDeterministicIndirectAmbient(waterHitN, 0.85);
            transmittedRadiance += throughput * mix(waterHitBase, waterHitSky, waterHitF);
#else
            transmittedRadiance += throughput *
                (unpackAlbedoUnorm(hit.albedoPacked) *
                 evaluateDeterministicIndirectAmbient(normalize(hit.normal), 0.85));
#endif
#if !defined(ORION_K2_TRANSPORT) && ORION_GLASS_TWO_INTERFACE_REFRACT
            rrGlassPaneTransmissionFilter = clamp(throughput, vec3(0.0), vec3(1.0));
#if GI_GLASS_DOMINANT_GUIDE
            glassLobeTransmissionWeight = rrGlassPaneTransmissionFilter;
#endif
#endif
            reachedEndpoint = true;
        }
        else
        {
            accumulatedGlassOpticalDist += hit.hitDistance;
            travelDirection = fallbackDir;
            opqHitPos = travelOrigin + fallbackDir * hit.hitDistance;
            opqHitNormal = normalize(hit.normal);
            opqHitAlbedo = unpackAlbedoUnorm(hit.albedoPacked);
            opqHitRoughness = hit.roughness;
            opqHitF0Metal = hit.f0Metal;
            opqHitEmission = hit.emission;
            opqHitPomSelfShadow = hit.pomSelfShadow;
            hitOpaqueReceiver = true;
            reachedEndpoint = true;
        }
#endif
    }

#if !(ORION_K1_GLASS_DEAD_STRIP_OPT && defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF)
    if(hitOpaqueReceiver)
    {
        transmissionInfo.waterPathLength = max(accumulatedGlassOpticalDist, 0.0);
        transmissionInfo.receiverWorldPos = opqHitPos;
        transmissionInfo.receiverNormal = opqHitNormal;
        transmissionInfo.receiverViewDirection = -travelDirection;
        transmissionInfo.receiverAlbedo = opqHitAlbedo;
        transmissionInfo.receiverRoughness = opqHitRoughness;
        transmissionInfo.receiverF0Metal = opqHitF0Metal;
        transmissionInfo.reachedUnderwaterReceiver = 1.0;
        transmissionInfo.waterSunVisibility = 1.0;
        transmissionInfo.receiverSelfEmissionRadiance = vec3(0.0);

        const float receiverCameraDist = length(
            opqHitPos - cam.viewInverse[3].xyz);

        // 2026-11-27: 100% 确定性零噪点着色（空气侧单发太阳可见性 + 确定性 VPT 局部光 +
        // 确定性动态光源 + 确定性半球环境光；彻底消除 1-spp RIS 与随机 GI 噪点）。
#if ORION_GLASS_RECEIVER_SKY_GI
        float glassRxSkyOpen = 0.0;
        if(opqHitNormal.y < -0.25)
        {
            glassRxSkyOpen = 0.0;
        }
#if ORION_OPAQUE_VIS_FASTPATH && !defined(ORION_K2I_COMPOSE_COMPUTE)
        else
        {
            const vec3 glassRxSkyRayDir = normalize(
                opqHitNormal * 0.35 + vec3(0.0, 0.85, 0.0));
            rayQueryEXT glassRxSkyQuery;
            rayQueryInitializeEXT(
                glassRxSkyQuery,
                topLevelAS,
                gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT,
                0x04u,
                opqHitPos + opqHitNormal * 0.05,
                0.02,
                glassRxSkyRayDir,
                48.0
            );
            while(rayQueryProceedEXT(glassRxSkyQuery)) {}
            if(rayQueryGetIntersectionTypeEXT(glassRxSkyQuery, true) ==
               gl_RayQueryCommittedIntersectionNoneEXT)
            {
                glassRxSkyOpen = 1.0;
            }
            else
            {
                glassRxSkyOpen = 0.0;
            }
        }
#else
        else
        {
            glassRxSkyOpen = 0.35;
        }
#endif
        // Only the sky term vanishes under full occlusion. Keep ambient below.
        vec3 skyTerm = vec3(0.0);
        if(glassRxSkyOpen > 0.0)
        {
            const vec3 glassRxSkyZenith =
                samplePhysicalClearSkyForAerialPerspective(vec3(0.0, 1.0, 0.0));
            vec3 glassRxSkyHemiDir =
                normalize(mix(opqHitNormal, vec3(0.0, 1.0, 0.0), 0.45));
            glassRxSkyHemiDir.y = max(glassRxSkyHemiDir.y, 0.03);
            const vec3 glassRxSkySample =
                samplePhysicalClearSkyForAerialPerspective(normalize(glassRxSkyHemiDir));
            const vec3 glassRxSkyGi = max(
                mix(glassRxSkyZenith, glassRxSkySample, 0.55),
                glassRxSkyZenith * 0.50);
            const float glassRxHemiLift = mix(
                0.68,
                1.0,
                clamp(opqHitNormal.y * 0.5 + 0.5, 0.0, 1.0));
            skyTerm = glassRxSkyGi * (0.55 * 1.8) * glassRxSkyOpen * glassRxHemiLift;
        }
        const vec3 glassRxIndirect =
            opqHitAlbedo * (
                skyTerm +
                evaluateDeterministicIndirectAmbient(opqHitNormal, glassRxSkyOpen) *
                    mix(0.15, 1.0, glassRxSkyOpen)
            );
#else
        const vec3 glassRxIndirect =
            opqHitAlbedo * evaluateDeterministicIndirectAmbient(opqHitNormal, 1.0);
#endif

        vec3 receiverRadiance =
            evaluateOpaqueSurfaceRadianceInMedium(
                opqHitPos,
                opqHitNormal,
                -travelDirection,
                opqHitAlbedo,
                max(opqHitRoughness, 0.05),
                opqHitF0Metal,
                opqHitEmission +
                    evaluateVLIEmitterRadianceAtHit(
                        opqHitPos, opqHitNormal, opqHitAlbedo),
                opqHitPomSelfShadow,
                sunDirection,
                false) +
            evaluateVPTExactFaceDirectLighting(
                opqHitPos,
                opqHitNormal,
                opqHitAlbedo) +
            evaluateDynamicLightDeterministicDirect(
                opqHitPos,
                opqHitNormal,
                opqHitAlbedo,
                receiverCameraDist) +
            glassRxIndirect;

        rrGlassPaneTransmissionFilter =
            clamp(throughput, vec3(0.0), vec3(1.0));
#if !defined(ORION_K2_TRANSPORT) && ORION_GLASS_TWO_INTERFACE_REFRACT && GI_GLASS_DOMINANT_GUIDE
        glassLobeTransmissionWeight = rrGlassPaneTransmissionFilter;
#endif
        transmittedRadiance += throughput * receiverRadiance;
    }
#endif

    if(!reachedEndpoint)
    {
        // 板数预算用尽：按视线仰角向物理天空平滑收尾，避免堆叠玻璃内部变黑，同时不给向下/室内暗角漏天光。
#if !defined(ORION_K2_TRANSPORT) && ORION_GLASS_TWO_INTERFACE_REFRACT
        rrGlassPaneTransmissionFilter =
            clamp(throughput, vec3(0.0), vec3(1.0));
#if GI_GLASS_DOMINANT_GUIDE
        glassLobeTransmissionWeight = rrGlassPaneTransmissionFilter;
#endif
#endif
#if ORION_GLASS_CAUSTICA_VOLUME
        transmittedRadiance += throughput * mix(
            getSurfaceAmbientRadiance() * 0.2,
            samplePhysicalClearSkyForAerialPerspective(viewDirection),
            smoothstep(-0.10, 0.15, viewDirection.y)
        );
#else
        transmittedRadiance += throughput * getSurfaceAmbientRadiance();
#endif
    }

    const vec3 surfaceReflection =
        reflectionRadiance * slabReflection + sunSpecularGlint + guideExit;

#if !defined(ORION_K2_TRANSPORT) && ORION_GLASS_RADIANCE_DOMINANCE_FIX
#if ORION_GLASS_FRESNEL_DOMINANCE
    g_glassReflectionDominatesPixel = (entryFresnel >= 0.50);
#else
    {
        const float reflRadLuma = dot(
            max(surfaceReflection, vec3(0.0)),
            vec3(0.2126, 0.7152, 0.0722));
        const float transRadLuma = dot(
            max(transmittedRadiance, vec3(0.0)),
            vec3(0.2126, 0.7152, 0.0722));
        g_glassReflectionDominatesPixel =
            (reflRadLuma >= max(transRadLuma, 1.0e-4));
    }
#endif
#endif

#if RR_STABLE_GLASS_RADIANCE
    // 反射瓣是零方差的确定性量，交给 RR 之后的合成路径单独加回。
    stableGlassRadiance = surfaceReflection;
#endif

#if GLASS_MEDIA_ACTIVE || GLASS_DETAIL_ACTIVE
    transmittedRadiance += mediumScatter;
#endif
#if GLASS_PROFILE_DIAG
#if RR_STABLE_GLASS_RADIANCE
    stableGlassRadiance = vec3(0.0);
#endif
    return glassProfileColor(transparentProfile, profileEvents, throughput, mediumScatter, surfaceReflection);
#else
#if defined(ORION_K1_GLASS_ONLY) && ORION_GLASS_K2_HANDOFF
    if(g_glassFogT >= 0.0)
    {
        g_glassHandoffReflection = surfaceReflection;
        g_glassHandoffThroughput = throughput;
    }
#endif
    return surfaceReflection + transmittedRadiance;
#endif
}

