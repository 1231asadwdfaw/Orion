// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef ORION_K2I_COMPOSE_COMPUTE
#ifndef ORION_SECTION_VERTEX_ADDR_BUFFER_DEFINED
#define ORION_SECTION_VERTEX_ADDR_BUFFER_DEFINED
layout(std430, binding = 21, set = 0) readonly buffer SectionVertexAddressBuffer {
    uvec4 vertexAddresses[];
} sectionVertexAddressBuffer;
#endif

layout(buffer_reference, scalar) readonly buffer GlossyVertexPos {
    float x, y, z;
};

vec3 glossyLoadVertexPos(uint64_t baseAddr, uint stride, uint vertexIndex)
{
    GlossyVertexPos p = GlossyVertexPos(baseAddr + uint64_t(vertexIndex) * uint64_t(stride));
    return vec3(p.x, p.y, p.z);
}
#endif

// ============================================================================
// 2026-11-10：glossy 反射链的俄罗斯轮盘 + 层数 LOD
//
// 实测依据（[PERF L10 GPU] + ORION_PERF_ABLATION=alt:0,3,2,1,10）：
//   base trace=16.12ms / noGlossy 9.64ms（-6.48，即反射链占 40%）
//   noGi -1.11ms / noRtao +0.09ms / shadow1of2 -0.01ms
// 而这条路径此前是**确定性跑满**：全文件没有 roulette（GI 路径有），
// 层数只受用户设置 mirrorBounceLimit(1..32) 约束，与表面粗糙度/距离无关。
//
// 两个开关（都在 CameraUBO 里，运行时改，不需重编）：
//   cam.giRayParams.w        > 0.5 ⇒ RR 生效      （ORION_GLOSSY_RR，默认开，=0 关）
//   cam.pomSecondaryParams.y > 0.5 ⇒ 层数 LOD 生效（ORION_GLOSSY_STEP_LOD，默认关，=1 开）
//
// 2026-11-16：上面两行的默认值此前与 Settings.cpp 不一致（代码要求 =1 才开，
// 注释写"默认开"），导致 RR 这份"半成品"实际从未生效。现在以代码为准对齐：
// RR 默认开（Settings.cpp 改成 =0 才关），层数 LOD 保持默认关（仍是 A/B 开关）。
// ============================================================================

// 2026-11-16：glossy RR 的两个调节旋钮（编译期，便于 A/B 出数）。
// 语义与回退见下方 RR 块。
#ifndef GLOSSY_RR_DEPTH_RAMP
#define GLOSSY_RR_DEPTH_RAMP 0.5
#endif

#ifndef GLOSSY_RR_SURVIVAL_FLOOR
#define GLOSSY_RR_SURVIVAL_FLOOR 0.35
#endif

uint orionGlossyRrSeed()
{
    const uvec2 p = rtLogicalPixelCoord();
    return (p.x * 1973u +
            p.y * 9277u +
            uint(cam.frameCount) * 26699u) | 1u;
}

// 私有 RNG：不动主采样流 state，避免改变已有噪声模式。
float orionGlossyRandNext(inout uint s)
{
    s = s * 747796405u + 2891336453u;
    uint w = ((s >> ((s >> 28u) + 4u)) ^ s) * 277803737u;
    w = (w >> 22u) ^ w;
    return float(w) * 2.3283064365386963e-10;
}

bool orionGlossyRrEnabled()
{
    return cam.giRayParams.w > 0.5f;
}

#ifndef GLOSSY_STEP_LOD_DEFAULT_ON
#define GLOSSY_STEP_LOD_DEFAULT_ON 1
#endif

bool orionGlossyStepLodEnabled()
{
    return (GLOSSY_STEP_LOD_DEFAULT_ON != 0) || (cam.pomSecondaryParams.y > 0.5f);
}

#ifndef GLOSSY_SHARC_CONTINUATION
#define GLOSSY_SHARC_CONTINUATION 1
#endif
// 2026-12-26 (§158): Lossless K2-Loc-Glossy indoor/high-gloss acceleration:
// 1) Resolve sun-backfacing / nighttime non-mirror diffuse walls directly from SHaRC
//    (exact per-texel albedo demod + emission, converged multi-bounce GI + local lights,
//    0 second-bounce RT ray) AFTER mirror PSR guide capture and pure-mirror bounce.
// 2) On 2nd-bounce continuation (opaqueContinuationCount >= 1): relax SHaRC distance
//    threshold (sqrt(3) -> 0.75) for indoor corners, skip 2km farLodTraceRadiance on sky miss,
//    and use Lambert direct sun for non-metal 2nd hits.
// 3) Pack direction octant into SER coherence hint. Rollback: set ORION_GLOSSY_S158_OPT 0.
#ifndef ORION_GLOSSY_S158_OPT
#define ORION_GLOSSY_S158_OPT 1
#endif
#ifndef WATER_REFLECT_SUN_OPT_V1
#define WATER_REFLECT_SUN_OPT_V1 1
#endif

#ifndef ORION_K2_INDIRECT_TRACE_ONLY
vec3 tracePrimaryGlossyReflectionRadiance(
    vec3 primarySurfaceOrigin,
    vec3 startOrigin,
    vec3 startDirection,
    vec3 sunDirection,
    float primarySurfaceRoughness,
    inout uint state,
    out float firstSpecularHitDistance,
    bool trackMirror, vec3 primaryNormal,
    out vec4 psrNormalRough, out vec4 psrDiffuseDistance, out vec3 psrSpecular
)
{
    firstSpecularHitDistance =
        65504.0;
    psrNormalRough = vec4(0.0);
    psrDiffuseDistance = vec4(0.0);
    psrSpecular = vec3(0.0);
    // Unfold world-space normals across the mirror planes in reverse bounce order.
    mat3 unfold = mat3(1.0) - 2.0 * outerProduct(primaryNormal, primaryNormal);
    float mirrorTravel = 0.0;

    // 2026-10-29 消融档 25/26：反射射线的距离上限。
    // 动机见档 24（noLabPbrMath）的同局实测：只把 roughness 换成常量 0.5，
    // trace 就从 16.30 掉到 9.91 ⇒ 钱在"反射射线打到哪里"，不在射线数。
    // 这里只截 tMax，材质 / 方向 / 采样数一概不动；超距按 miss 处理（rmiss 给天空色），
    // 所以观感是"远处反射变空"，属探针专用。
    // 2026-10-30 默认：反射射线距离预算 96 格（原来是 10000 = 不限）。
    //
    // 依据同局 A/B（alt:0,25/26）：tMax=96 -> 1.85 ms，tMax=48 -> 1.95 ms，
    // 两者几乎相同 ⇒ 省下的钱来自「打空的射线不必走完整个 BVH」，
    // 而不是「打到远处几何」。96 格以内的反射完全正确。
    //
    // 回退：消融档 32（glossyBudgetOff）回到 10000；
    //       或把下面的 kGlossyRayBudget 改回 10000.0f。
    // 2026-10-30 回退：96 -> 10000。tMax 截断会让"本该打到远处几何"的反射
    // 回落到天空色，天空明显更亮 ⇒ 室内被整体抬亮（用户实机反馈）。
    // 这条副作用当初评估不足；收益 1.85 ms 先放弃，探针档 25/26/32 保留以便复测。
    const float kGlossyRayBudget = 10000.0;

    float glossyRayMaxDistance =
        (cam.perfAblationStage.x == 32u)
            ? 10000.0
            : kGlossyRayBudget;

    if(cam.perfAblationStage.x == 25u)
    {
        glossyRayMaxDistance = 48.0;
    }
    else if(cam.perfAblationStage.x == 26u)
    {
        glossyRayMaxDistance = 96.0;
    }
    // 2026-11-01 档 35：tMax=192（12 区块）。与 25/26 一起给出远场替换
    // （SSR / SSPT / 天空）能省多少钱的三段上限：
    //   26 vs base = 96 格以外全部的钱；26 vs 35 = 6–12 区块段（96–192 格）；
    //   35 vs base = 12 区块以外。口径同 25/26：只截 tMax，超距按 miss 回
    //   天空色，观感不正确是定义，探针专用。
    else if(cam.perfAblationStage.x == 35u)
    {
        glossyRayMaxDistance = 192.0;
    }

    const float WATER_IOR =
        1.33;

    const float WATER_F0 =
        0.0200593;

    const vec3 WATER_ABSORPTION =
        waterAbsorptionColor();
        const vec3 WATER_SCATTER_COLOR = waterScatterColor();

const float WATER_EXTINCTION_DISTANCE =
    16.0;

    const float RAY_BIAS =
        0.001;

    const int MAX_WATER_INTERFACE_STEPS =
    6;


// A3-4：Primary glossy 命中第一个 opaque 后，
// 最多允许 1 次额外 PBR indirect continuation。
const int MAX_OPAQUE_INDIRECT_CONTINUATIONS =
    1;

// 2026-10-03 镜厅（用户要求）：**纯镜面**命中（LabPBR 金属 + 粗糙度 < 0.05）走
// **确定性镜像续弹**（reflect 方向，无随机采样），层数由 UBO 控制（1..32）。
// 非镜面命中走原有随机续弹（上限不变）。
const int MIRROR_BOUNCE_HARD_CAP = 32;
const int MAX_PATH_TRACE_STEPS =
    MAX_WATER_INTERFACE_STEPS +
    MIRROR_BOUNCE_HARD_CAP +
    MAX_OPAQUE_INDIRECT_CONTINUATIONS +
    2;


vec3 throughput =
    vec3(1.0);


vec3 accumulatedRadiance =
    vec3(0.0);


vec3 currentOrigin =
    startOrigin;


vec3 currentDirection =
    normalize(
        startDirection
    );


bool insideWater =
    false;


int waterInterfaceStepCount =
    0;
#ifndef ORION_GLOSSY_GLASS_FIX_S166_OPT
#define ORION_GLOSSY_GLASS_FIX_S166_OPT 1
#endif
#if ORION_GLOSSY_GLASS_FIX_S166_OPT
int glossyGlassPassCount =
    0;
bool glossyAppliedGlassTint =
    false;
#endif


// 2026-11-03：本像素在这条路径上已经走过的**水内光程**（格）。
// 只服务吸收项的浅水软化，与 transmissionInfo.waterPathLength（导给
// SSS/焦散的那份）互不影响。
float waterPathTravelled =
    0.0;

// 浅水区厚度（格）。与 18617 处那条"已确认 0~3 格保持高通透"同值；
// 那份声明在另一个作用域里、主走查取不到，所以这里自带一份。
const float kShallowWaterDistance =
    3.0;


int opaqueContinuationCount =
    0;


// 2026-10-03 镜厅：已完成的确定性镜像弹射层数与上限（UBO 水尾块保留槽 2）
int mirrorBounceCount =
    0;

int mirrorBounceLimit =
    clamp(int(cam.waterFftParams2.y + 0.5), 1, MIRROR_BOUNCE_HARD_CAP);

// 首次命中后按粗糙度/距离收紧的**有效**层数（见下方 pathStep==0 段）。
uint orionGlossyRrState = orionGlossyRrSeed();
int orionGlossyBounceLimit = mirrorBounceLimit;
// PSR regression notes: docs/decisions/mirror-psr.md. Never infer delta from the floored BRDF alone.
float glossyConeSpread =
    // The BRDF floor is 0.05 even for a perfect mirror. Its ray has zero spread.
    (trackMirror || primarySurfaceRoughness < 0.05)
        ? 0.0
        : clamp(primarySurfaceRoughness * 0.35, 0.0, 0.35);

#if GLOSSY_SHARC_CONTINUATION
float glossyRoughnessPrev = clamp(primarySurfaceRoughness, 0.0, 0.99);
const bool glossySharcEnabled = sharcQueryActive() && (cam.perfPrimary.z > 0u);
#endif


for(
    int pathStep = 0;
    pathStep < MAX_PATH_TRACE_STEPS;
    ++pathStep
)
    {
        hit.hitDistance =
            1.0;


        hit.state = makeTraceState(RT_PURPOSE_FULL) | packRayConeSpreadState(glossyConeSpread);
        // The shared secondary hit shader uses diffuse mip filtering unless
        // explicitly told to fetch mip 0. Keep it exact through the PSR endpoint.
        if(trackMirror)
        {
            hit.state |= RT_STATE_EXACT_RECEIVER_BIT;
        }

        // Preserve primary POM and texel alignment through deterministic mirrors.
        if(!trackMirror && secondaryRayPomSkipEnabled())
        {
            hit.state |= RT_STATE_GI_NO_POM_BIT;
        }

        // ================================================================
        // 2026-11-16：俄罗斯轮盘从"固定阈值筛选"改成 GI 同形的**存活概率模型**。
        //
        // 旧写法（q < 0.30 才掷骰，存活概率 = q）在镜面链上形同虚设：金属每跳
        // 只乘一个 Fresnel（0.9+），q 永远 > 0.3 ⇒ RR 一次也不触发，深度完全由
        // 整数 mirrorBounceLimit 决定 ⇒ "镜子里映镜子少一层"肉眼可见，且空房间
        // 和堆满镜面的房间付一样的射线钱。
        //
        //   term      = (1 - q) + GLOSSY_RR_DEPTH_RAMP * depthRamp
        //   depthRamp = max(0, pathStep / cap - 0.4)   // 前 40% cap 不参与
        //   survival  = clamp(1 - term, 0.35, 1)
        //   存活      ⇒ throughput /= survival          // 无偏，权重 ≤ 2.86×
        //
        // 语义：q 越高（镜面越亮、Fresnel 越接近 1）越难终止；越接近 cap 越容易
        // 终止 ⇒ 同一条链里亮的自动多弹、暗的自动早停，**期望**深度低于 cap，
        // 但 cap 仍是硬上限（纯镜面的 :433 判断照样先返回）。第一跳不抽签，保证
        // 主反射始终存在；抽签用私有 RNG state，不动主采样流。
        //
        // 0.35 的地板只抬方差、不引入偏差（推导见 docs/decisions/russian-roulette.md）。
        // 回退：ORION_GLOSSY_RR=0 整块不执行；或 -DGLOSSY_RR_DEPTH_RAMP=0 只留亮度项；
        //       -DGLOSSY_RR_SURVIVAL_FLOOR=1.0 回到"只抽签不减预算"的极端保守档。
        // ================================================================
        if(!trackMirror && orionGlossyRrEnabled() && pathStep > 0)
        {
            const float orionQ =
                clamp(max(throughput.r, max(throughput.g, throughput.b)), 0.0, 1.0);

            // 萤火虫闸：throughput 已 ≈ 0 的路径继续抽签，只会把 1/0.02 的权重
            // 抬得更离谱。改动前同样是硬 return，行为不变。
            if(orionQ < 0.02)
            {
                return accumulatedRadiance;
            }

            const float orionDepthRamp =
                max(
                    0.0,
                    float(pathStep) / float(max(orionGlossyBounceLimit, 1)) - 0.4
                );

            const float orionSurvival =
                clamp(
                    1.0 - ((1.0 - orionQ) + GLOSSY_RR_DEPTH_RAMP * orionDepthRamp),
                    GLOSSY_RR_SURVIVAL_FLOOR,
                    1.0
                );

            if(orionSurvival < 1.0)
            {
                if(orionGlossyRandNext(orionGlossyRrState) > orionSurvival)
                {
                    return accumulatedRadiance;
                }

                throughput /= orionSurvival;
            }
        }

        // 2026-12-25 (§145E): Clamp Overworld glossy reflection ray by exact Y ∈ [-64.5, 320.5] bounds (100% lossless).
        const float effGlossyRayMaxDist =
            overworldRayBoundTMax(currentOrigin, currentDirection, glossyRayMaxDistance);
#if ORION_GLOSSY_GLASS_FIX_S166_OPT
        const uint glossyRayCullMask =
            (glossyGlassPassCount >= 2) ? (g_secondaryCullMask & 0x04u) : g_secondaryCullMask;
#else
        const uint glossyRayCullMask = g_secondaryCullMask;
#endif
// 2026-12-29 Batch 3: 100% lossless 5-bit SER coherence hint separating 1-bounce rough
// shading (primarySurfaceRoughness >= 0.35, exits immediately after bounce 0) from 2-bounce
// smooth/mirror shading in Ada SER hardware. Rollback: set ORION_GLOSSY_S169_LOSSLESS_OPT 0.
#ifndef ORION_GLOSSY_S169_LOSSLESS_OPT
#define ORION_GLOSSY_S169_LOSSLESS_OPT 1
#endif
#if ORION_GLOSSY_S158_OPT
        const uint glossySerHint =
#if ORION_GLOSSY_S169_LOSSLESS_OPT
            (uint(primarySurfaceRoughness >= 0.35) << 4u) |
#endif
            (uint(pathStep > 0) << 3u) |
            (currentDirection.x >= 0.0 ? 1u : 0u) |
            (currentDirection.y >= 0.0 ? 2u : 0u) |
            (currentDirection.z >= 0.0 ? 4u : 0u);
#else
        const uint glossySerHint = uint(pathStep);
#endif
#if defined(RT_ENABLE_SER) && ORION_SER_FUSED_ONLY
        serTraceRay(
            currentOrigin,
            0.001,
            currentDirection,
            effGlossyRayMaxDist,
            secondaryTraverseFlags(),
            glossyRayCullMask,
            glossySerHint
        );
#else
#ifdef RT_ENABLE_SER
        // Perf-L10.8: same ray, same flags; SER only reschedules the hit shader.
        if(cam.perfSerAb.z != 0u)
        {
            serTraceRay(
                currentOrigin,
                0.001,
                currentDirection,
                effGlossyRayMaxDist,
                secondaryTraverseFlags(),
                glossyRayCullMask,
                glossySerHint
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
                glossyRayCullMask,
                0,
                0,
                0,
                currentOrigin,
                0.001,
                currentDirection,
                effGlossyRayMaxDist,
                0
            );
        }
#endif


        if(pathStep == 0)
        {
            if(payload.hitDistance >= 0.0)
            {
                vec3 firstSpecularHitPos =
                    currentOrigin +
                    currentDirection *
                    payload.hitDistance;

                firstSpecularHitDistance =
                    length(
                        firstSpecularHitPos -
                        primarySurfaceOrigin
                    );
            }
            else
            {
                firstSpecularHitDistance =
                    65504.0;
            }
        }

        // 层数 LOD：首次命中后按表面粗糙度与命中距离收紧镜面弹射层数。
        if(!trackMirror && pathStep == 0 && orionGlossyStepLodEnabled())
        {
            const float orionGlossyRough =
                clamp(payload.roughness, 0.0, 1.0);

            if(orionGlossyRough > 0.30 || firstSpecularHitDistance > 32.0)
            {
                orionGlossyBounceLimit = min(orionGlossyBounceLimit, 2);
            }
            else if(orionGlossyRough > 0.15 || firstSpecularHitDistance > 16.0)
            {
                orionGlossyBounceLimit = min(orionGlossyBounceLimit, 4);
            }
        }


        // =============================================
        // Sky
        // =============================================

        if(payload.hitDistance < 0.0)
{
#if ORION_FAR_VOXEL_RT_PHASE2 && !defined(ORION_K2I_COMPOSE_COMPUTE)
    // Far-Field Voxel RT (Phase 2): 近场反射 miss 后命中 4km 真远景山体/森林/建筑（含水面/玻璃/金属倒影）
    // 2026-12-26 (§158): Only trace 2km far-LOD voxel march on primary/mirror reflections (opaqueContinuationCount == 0),
    // skipping wasted 2nd-bounce diffuse-GI sky-miss marches.
    float farReflT = -1.0;
    vec3 farReflRad = vec3(0.0);
    if (
#if ORION_GLOSSY_S158_OPT
        opaqueContinuationCount == 0 &&
#endif
        farLodTraceRadiance(
            currentOrigin, currentDirection, sunDirection,
            4.0, min(glossyRayMaxDistance, 2048.0),
            true, false,
            farReflT, farReflRad))
    {
        if (pathStep == 0)
        {
            firstSpecularHitDistance = length((currentOrigin + currentDirection * farReflT) - primarySurfaceOrigin);
        }
        return accumulatedRadiance + throughput * farReflRad;
    }
#endif
    // The in-water segment is already Beer-Lambert attenuated in
    // throughput.  Preserve the environment term instead of producing a
    // black reflection fragment at a fluid-section boundary.
    return
        accumulatedRadiance +
        throughput *
        unpackAlbedoUnorm(payload.albedoPacked);
}


        // 后续 visibility trace 会覆盖 payload，
        // 所以这里必须立即保存。
        float hitDistance =
            payload.hitDistance;


        vec3 hitNormal =
            normalize(
                payload.normal
            );


        vec3 hitAlbedo =
            unpackAlbedoUnorm(payload.albedoPacked);


        const uint hitState =
            payload.state;


        float hitMaterialId =
            getLegacyMaterialId(hitState);


        float hitRoughness =
            payload.roughness;


        float hitF0Metal =
            payload.f0Metal;


        vec3 hitEmission =
            payload.emission;


        float hitPOMSelfShadow =
            clamp(
                payload.pomSelfShadow,
                0.0,
                1.0
            );


        vec3 hitPos =
            currentOrigin +
            currentDirection *
            hitDistance;


        // 当前 ray segment 真正在水中传播。
        if(insideWater)
        {
#ifndef VPT_WATER_SHALLOW_ABSORPTION
// 1 = 前 WATER_SHALLOW_DISTANCE 格几乎不吸收（**当前默认**，与本文件
//     18617 那条注释的"0~3 格保持高通透 / 约 16 格后水底基本不可见"一致）。
// 0 = 逐段满吸收（2026-11-03 之前的行为：1 格就 0.84、5 格 0.41 ⇒ 一片蓝）。
#define VPT_WATER_SHALLOW_ABSORPTION 1
#endif
#if VPT_WATER_SHALLOW_ABSORPTION
            // 吸收只作用在"累计光程超出浅水区"的那部分，按段增量算，
            // 所以海洋那种连续深水仍然会按真实深度衰减（10 格 ≈ 0.28 透过）。
            const float previousWaterPath = waterPathTravelled;
            waterPathTravelled += hitDistance;
            const float absorbedDepth =
                max(waterPathTravelled - kShallowWaterDistance, 0.0) -
                max(previousWaterPath - kShallowWaterDistance, 0.0);
            throughput *=
                exp(-WATER_ABSORPTION * absorbedDepth);
#else
            waterPathTravelled += hitDistance;
            throughput *=
                exp(
                    -WATER_ABSORPTION *
                    hitDistance
                );
#endif
        }


        // =============================================
        // Opaque hit
        // =============================================

    // A transmission or a non-opaque hit ends the planar PSR chain.
    trackMirror = trackMirror && hitMaterialId <= 0.5 &&
        getHitClass(payload.state) == RT_HIT_OPAQUE &&
        (payload.state & RT_STATE_PARTICLE_BIT) == 0u;
if(hitMaterialId <= 0.5)
{
    // 2026-12-23 (§133): 设置里的「镜面弹射层数」(mirrorBounceLimit) 严格只作用于不透明金属镜面方块，
    // 绝不触发于任何玻璃/半透明/粒子表面（玻璃走独立折射/反射优化路径）。
    const float hitMetallicFast =
        decodeMetallicFromCode(decodeF0MetalCode(hitF0Metal));
    const bool hitIsPureMirror =
        getHitClass(payload.state) == RT_HIT_OPAQUE &&
        (payload.state & RT_STATE_PARTICLE_BIT) == 0u &&
        hitMetallicFast > 0.5 &&
        hitRoughness < 0.05;

#ifndef ORION_GLOSSY_S161_OPT
#define ORION_GLOSSY_S161_OPT 1
#endif
#if GLOSSY_SHARC_CONTINUATION
#if ORION_GLOSSY_S161_OPT
    bool glossySharcMetaValid = false;
    SharcParameters glossySharcParams;
    float glossySharcVoxelSize = 1.0;
#endif
    if(!trackMirror && !hitIsPureMirror && glossySharcEnabled)
    {
#if ORION_GLOSSY_S161_OPT
        glossySharcParams = sharcBuildParameters();
        const uint glossySharcLevel = HashGridGetLevel(
            hitPos, glossySharcParams.hashGridParameters);
        glossySharcVoxelSize = HashGridGetVoxelSize(
            glossySharcLevel, glossySharcParams.hashGridParameters);
        glossySharcMetaValid = true;
#else
        SharcParameters glossySharcParams = sharcBuildParameters();
        const uint glossySharcLevel = HashGridGetLevel(
            hitPos, glossySharcParams.hashGridParameters);
        const float glossySharcVoxelSize = HashGridGetVoxelSize(
            glossySharcLevel, glossySharcParams.hashGridParameters);
#endif
        const float glossySharcR = min(glossyRoughnessPrev, 0.99);
        const float glossySharcAlpha = glossySharcR * glossySharcR;
        const float glossySharcFootprint = hitDistance *
            sqrt(0.5 * glossySharcAlpha * glossySharcAlpha /
                 max(1.0 - glossySharcAlpha * glossySharcAlpha, 1.0e-5));
#if ORION_GLOSSY_S158_OPT
        const float sharcMinDistFactor =
            (opaqueContinuationCount >= 1) ? 0.75 : sqrt(3.0);
        if(hitDistance > glossySharcVoxelSize * sharcMinDistFactor &&
           glossySharcFootprint > glossySharcVoxelSize)
#else
        if(hitDistance > glossySharcVoxelSize * sqrt(3.0) &&
           glossySharcFootprint > glossySharcVoxelSize)
#endif
        {
            SharcHitData glossySharcHit;
            glossySharcHit.positionWorld = hitPos;
            glossySharcHit.normalWorld =
                dot(hitNormal, currentDirection) > 0.0 ? -hitNormal : hitNormal;
            glossySharcHit.materialDemodulation = max(hitAlbedo, vec3(0.05));
            glossySharcHit.emissive = hitEmission;
            vec3 glossySharcRad = vec3(0.0);
            if(SharcGetCachedRadiance(
                glossySharcParams, glossySharcHit, glossySharcRad, false))
            {
                return accumulatedRadiance + throughput * glossySharcRad;
            }
        }
    }
#endif

    // =================================================
    // A3-4
    //
    // 当前 opaque 自己的 local radiance：
    //
    // emission
    // +
    // 完整 PBR direct sun
    // =================================================

    // 2026-10-03 镜厅：**纯镜面**（LabPBR 金属 + 粗糙度 < 0.05）命中：
    //   · 不累加镜面自己的表面辐射（眼睛从镜面只该看到反射像）
    //   · 走确定性镜像续弹（reflect 方向，吞吐 × Fresnel，无随机采样）
    //   · 层数到顶 → 退化为普通墙面观感（拿它自己的 direct/自发光兜底）并返回
    // 非镜面命中走原有随机续弹（上限与行为都不变）。
    if(trackMirror)
    {
        mirrorTravel += hitDistance;
        if(hitIsPureMirror)
        {
            unfold = unfold * (mat3(1.0) - 2.0 * outerProduct(hitNormal, hitNormal));
        }
        else if(mirrorTravel > 0.0 && mirrorTravel < 50000.0)
        {
            // Lock the first non-delta surface. Later GI must not replace its guides.
            trackMirror = false;
            int code = decodeF0MetalCode(hitF0Metal);
            float r = clamp(hitRoughness, 0.0, 1.0);
            psrNormalRough = vec4(normalize(unfold * hitNormal), r);
            psrDiffuseDistance = vec4(throughput * hitAlbedo *
                (1.0 - decodeMetallicFromCode(code)), mirrorTravel);
            psrSpecular = throughput * rrEnvBRDFApprox2(decodeBaseF0(code, hitAlbedo),
                r * r, abs(dot(hitNormal, currentDirection)));
        }
    }

    if(hitIsPureMirror)
    {
        if(mirrorBounceCount >= orionGlossyBounceLimit)
        {
            const vec3 surfaceRadiance =
                evaluateOpaqueSurfaceRadiance(
                    hitPos,
                    hitNormal,
                    -currentDirection,
                    hitAlbedo,
                    hitRoughness,
                    hitF0Metal,
                    hitEmission,
                    hitPOMSelfShadow,
                    sunDirection
                );

            accumulatedRadiance +=
                throughput *
                surfaceRadiance;

            return
                accumulatedRadiance;
        }

        const float mirrorNdotV =
            max(
                dot(
                    hitNormal,
                    -currentDirection
                ),
                0.0
            );

        if(mirrorNdotV <= 1.0e-5)
        {
            return
                accumulatedRadiance;
        }

        const int mirrorF0Code =
            decodeF0MetalCode(
                hitF0Metal
            );

        const vec3 mirrorF0 =
            decodeBaseF0(
                mirrorF0Code,
                hitAlbedo
            );

        throughput *=
            fresnelConductorOrSchlick(
                mirrorNdotV,
                mirrorF0,
                mirrorF0Code
            );

        currentOrigin =
            hitPos +
            hitNormal *
            RAY_BIAS;

        currentDirection =
            reflect(
                currentDirection,
                hitNormal
            );

        mirrorBounceCount +=
            1;

        continue;
    }

#ifndef ORION_GLOSSY_S166_OPT
#define ORION_GLOSSY_S166_OPT 1
#endif
// 2026-12-29 Reflection Anti-Flicker Root Fix:
// Never paste raw world-space SHaRC voxels directly onto sharp/smooth mirror
// reflections at bounce 0 (bypassing cone footprint check caused visible voxel
// shimmer & HIT/MISS strobing under DLSS-RR, which preserves sharp reflections).
// Sharp reflections evaluate exact direct/emission on bounce 0 and query SHaRC
// cleanly on bounce 1 (opaqueContinuationCount >= 1) via Site 1 footprint gate.
// Rollback: -DORION_GLOSSY_SHARP_SHARC_GUARD=0.
#ifndef ORION_GLOSSY_SHARP_SHARC_GUARD
#define ORION_GLOSSY_SHARP_SHARC_GUARD 1
#endif
#if GLOSSY_SHARC_CONTINUATION && ORION_GLOSSY_S158_OPT
    // Sun-backfacing or nighttime non-mirror diffuse wall: zero direct sunlight on this face
    // (no sharp sun shadow edge to soften), so SHaRC delivers exact per-texel albedo + emission
    // + converged multi-bounce GI + local lamps with 0 second-bounce RT rays.
#if ORION_GLOSSY_SHARP_SHARC_GUARD
    if(!trackMirror &&
       (opaqueContinuationCount >= 1 || primarySurfaceRoughness >= 0.35) &&
       glossySharcEnabled && hitMetallicFast < 0.5 && hitRoughness >= 0.12)
#elif ORION_GLOSSY_S166_OPT
    if(glossySharcEnabled && hitMetallicFast < 0.5 && hitRoughness >= 0.12)
#else
    if(glossySharcEnabled && hitMetallicFast < 0.5 && hitRoughness >= 0.25)
#endif
    {
        const vec3 sharcFaceN =
            dot(hitNormal, currentDirection) > 0.0 ? -hitNormal : hitNormal;
        if(sunDirection.y <= 0.02 || dot(sharcFaceN, sunDirection) <= 0.0)
        {
#if ORION_GLOSSY_S161_OPT
            if(!glossySharcMetaValid)
            {
                glossySharcParams = sharcBuildParameters();
                const uint lvl = HashGridGetLevel(
                    hitPos, glossySharcParams.hashGridParameters);
                glossySharcVoxelSize = HashGridGetVoxelSize(
                    lvl, glossySharcParams.hashGridParameters);
                glossySharcMetaValid = true;
            }
            if(hitDistance > glossySharcVoxelSize * 1.2)
            {
                SharcHitData glossySharcHitBack;
                glossySharcHitBack.positionWorld = hitPos;
                glossySharcHitBack.normalWorld = sharcFaceN;
                glossySharcHitBack.materialDemodulation = max(hitAlbedo, vec3(0.05));
                glossySharcHitBack.emissive = hitEmission;
                vec3 glossySharcRadBack = vec3(0.0);
                if(SharcGetCachedRadiance(
                    glossySharcParams, glossySharcHitBack, glossySharcRadBack, false))
                {
                    return accumulatedRadiance + throughput * glossySharcRadBack;
                }
            }
#else
            SharcParameters glossySharcParamsBack = sharcBuildParameters();
            const uint glossySharcLevelBack = HashGridGetLevel(
                hitPos, glossySharcParamsBack.hashGridParameters);
            const float glossySharcVoxelBack = HashGridGetVoxelSize(
                glossySharcLevelBack, glossySharcParamsBack.hashGridParameters);
            if(hitDistance > glossySharcVoxelBack * 1.2)
            {
                SharcHitData glossySharcHitBack;
                glossySharcHitBack.positionWorld = hitPos;
                glossySharcHitBack.normalWorld = sharcFaceN;
                glossySharcHitBack.materialDemodulation = max(hitAlbedo, vec3(0.05));
                glossySharcHitBack.emissive = hitEmission;
                vec3 glossySharcRadBack = vec3(0.0);
                if(SharcGetCachedRadiance(
                    glossySharcParamsBack, glossySharcHitBack, glossySharcRadBack, false))
                {
                    return accumulatedRadiance + throughput * glossySharcRadBack;
                }
            }
#endif
        }
    }
#endif

#if ORION_GLOSSY_S158_OPT
#if GLOSSY_SHARC_CONTINUATION && ORION_GLOSSY_S161_OPT
    // 2026-12-27 (§161): On smooth glossy reflections hitting an indoor/shadowed sun-facing diffuse
    // wall (about to spawn a 2nd-bounce RT ray), capture exact sunTransmittance during direct-sun
    // evaluation. If proven fully occluded (0 direct sun -> no sharp sunlit shadow edge), resolve
    // via SHaRC (exact per-texel albedo + emission + multi-bounce GI + local lamps) and skip the
    // entire 2nd-bounce RT ray + 2nd rchit + 2nd shadow ray.
    const bool probeShadowedWallSharc =
#if ORION_GLOSSY_SHARP_SHARC_GUARD
        false;
#else
        (opaqueContinuationCount == 0) &&
        !trackMirror &&
        glossySharcEnabled &&
        (hitMetallicFast < 0.5) &&
        (hitRoughness >= 0.25) &&
        (primarySurfaceRoughness < 0.35);
#endif
    if(probeShadowedWallSharc)
    {
        g_captureDirectSunTrans = true;
        g_capturedDirectSunValid = false;
    }
#endif
#ifndef ORION_GLOSSY_S163_OPT
#define ORION_GLOSSY_S163_OPT 1
#endif
    const bool glossyUseDiffuseSunOnly =
        (hitMetallicFast < 0.5) &&
        (opaqueContinuationCount >= 1
#if ORION_GLOSSY_S163_OPT
         || (primarySurfaceRoughness >= 0.35 && hitRoughness >= 0.40)
#endif
        );
    vec3 surfaceRadiance =
        glossyUseDiffuseSunOnly
            ? (hitEmission +
               evaluateDirectSunLightingDiffuseInMedium(
                   hitPos,
                   hitNormal,
                   hitAlbedo,
                   hitF0Metal,
                   hitPOMSelfShadow,
                   sunDirection,
                   false
               ))
            : evaluateOpaqueSurfaceRadiance(
                  hitPos,
                  hitNormal,
                  -currentDirection,
                  hitAlbedo,
                  hitRoughness,
                  hitF0Metal,
                  hitEmission,
                  hitPOMSelfShadow,
                  sunDirection
              );
#if GLOSSY_SHARC_CONTINUATION && ORION_GLOSSY_S161_OPT
    if(probeShadowedWallSharc)
    {
        g_captureDirectSunTrans = false;
        if(g_capturedDirectSunValid &&
           max(g_capturedDirectSunTrans.r,
               max(g_capturedDirectSunTrans.g, g_capturedDirectSunTrans.b)) <= 1.0e-5)
        {
            if(!glossySharcMetaValid)
            {
                glossySharcParams = sharcBuildParameters();
                const uint lvlSh = HashGridGetLevel(
                    hitPos, glossySharcParams.hashGridParameters);
                glossySharcVoxelSize = HashGridGetVoxelSize(
                    lvlSh, glossySharcParams.hashGridParameters);
                glossySharcMetaValid = true;
            }
            if(hitDistance > glossySharcVoxelSize * 1.2)
            {
                SharcHitData glossySharcHitSh;
                glossySharcHitSh.positionWorld = hitPos;
                glossySharcHitSh.normalWorld =
                    dot(hitNormal, currentDirection) > 0.0 ? -hitNormal : hitNormal;
                glossySharcHitSh.materialDemodulation = max(hitAlbedo, vec3(0.05));
                glossySharcHitSh.emissive = hitEmission;
                vec3 glossySharcRadSh = vec3(0.0);
                if(SharcGetCachedRadiance(
                    glossySharcParams, glossySharcHitSh, glossySharcRadSh, false))
                {
                    return accumulatedRadiance + throughput * glossySharcRadSh;
                }
            }
        }
    }
#endif
#else
    vec3 surfaceRadiance =
        evaluateOpaqueSurfaceRadiance(
            hitPos,
            hitNormal,
            -currentDirection,
            hitAlbedo,
            hitRoughness,
            hitF0Metal,
            hitEmission,
            hitPOMSelfShadow,
            sunDirection
        );
#endif

    accumulatedRadiance +=
        throughput *
        surfaceRadiance;

#ifndef GLOSSY_ROUGH_SKIP_CONTINUATION
#define GLOSSY_ROUGH_SKIP_CONTINUATION 1
#endif
#if GLOSSY_ROUGH_SKIP_CONTINUATION
    if(primarySurfaceRoughness >= 0.35)
    {
        return accumulatedRadiance;
    }
#endif


    // =================================================
    // 已经完成一次 opaque indirect continuation。
    //
    // 第二个 opaque 就是终点：
    // 取它自己的 emission + direct，然后返回。
    // =================================================

    if(
        opaqueContinuationCount >=
        MAX_OPAQUE_INDIRECT_CONTINUATIONS
    )
    {
        return
            accumulatedRadiance;
    }


    // =================================================
    // 当前 opaque 的 view/outgoing direction
    // =================================================

    vec3 bounceV =
        normalize(
            -currentDirection
        );


    float bounceNdotV =
        max(
            dot(
                hitNormal,
                bounceV
            ),
            0.0
        );


    if(bounceNdotV <= 1.0e-5)
    {
        return
            accumulatedRadiance;
    }


    // =================================================
    // LabPBR material decode
    // =================================================

    int hitF0MetalCode =
        decodeF0MetalCode(
            hitF0Metal
        );


    float hitMetallic =
        decodeMetallicFromCode(
            hitF0MetalCode
        );


    vec3 bounceF0 =
        decodeBaseF0(
            hitF0MetalCode,
            hitAlbedo
        );


    float bounceRoughness =
        max(
            hitRoughness,
            0.05
        );


    // =================================================
    // Fresnel-based lobe selection
    //
    // 和已经确认的 A3-1 使用相同规则。
    // =================================================

    vec3 bounceFForChoice =
        fresnelConductorOrSchlick(
            bounceNdotV,
            bounceF0,
            hitF0MetalCode
        );


    float bounceFMax =
        max(
            max(
                bounceFForChoice.r,
                bounceFForChoice.g
            ),
            bounceFForChoice.b
        );


    float bounceSpecularProbability =
        hitMetallic > 0.5
            ? 1.0
            : clamp(
                bounceFMax,
                0.05,
                0.95
            );


    bool chooseBounceSpecular =
        rand(state) <
        bounceSpecularProbability;


    vec3 bounceDirection =
        vec3(0.0);


    vec3 bounceWeight =
        vec3(0.0);


    // =================================================
    // GGX Specular continuation
    // =================================================

    if(chooseBounceSpecular)
    {
        vec3 bounceH =
            sampleGGXVNDF(
                hitNormal,
                bounceV,
                bounceRoughness,
                vec2(rand(state), rand(state))
            );


        float bounceVdotH =
            max(
                dot(
                    bounceV,
                    bounceH
                ),
                0.0
            );


        float bounceNdotH =
            max(
                dot(
                    hitNormal,
                    bounceH
                ),
                0.0
            );


        bounceDirection =
            normalize(
                reflect(
                    -bounceV,
                    bounceH
                )
            );


        float bounceNdotL =
            max(
                dot(
                    hitNormal,
                    bounceDirection
                ),
                0.0
            );


        if(
            bounceVdotH <= 1.0e-5 ||
            bounceNdotH <= 1.0e-5 ||
            bounceNdotL <= 1.0e-5
        )
        {
            return
                accumulatedRadiance;
        }


        vec3 bounceF =
            fresnelConductorOrSchlick(
                bounceVdotH,
                bounceF0,
                hitF0MetalCode
            );

#if ORION_THIN_FILM_IRIDESCENCE
        {
            float bFilmW, bFilmD, bFilmIor;
            computeThinFilmParams(
                hitPos, hitAlbedo, bounceRoughness, hitMetallic,
                hitF0MetalCode, 0.0, bFilmW, bFilmD, bFilmIor);
            bounceF = applyThinFilmFresnel(bounceF, bounceVdotH, bFilmW, bFilmD, bFilmIor);
        }
#endif

        // 2026-12-05 半成品补完：间接反射也吃静态清漆。
        // 光滑底材的 VNDF 弹射方向已接近镜面，这里只把 Fresnel 抬向清漆
        // 的 0.04（IOR 1.5），不新增射线。
        // A/B：-DORION_GLOSSY_CLEARCOAT=0 逐位回退。
#ifndef ORION_GLOSSY_CLEARCOAT
#define ORION_GLOSSY_CLEARCOAT 1
#endif
#if ORION_GLOSSY_CLEARCOAT
        {
            const float glossyStaticCoat = clamp(
                (1.0 - sqrt(clamp(bounceRoughness, 0.0, 1.0))) * 1.2 - 0.5,
                0.0,
                1.0) * (1.0 - clamp(hitMetallic, 0.0, 1.0));
            bounceF = mix(bounceF, vec3(0.04), glossyStaticCoat * 0.65);
        }
#endif


        float bounceG =
            geometrySmith(
                hitNormal,
                bounceV,
                bounceDirection,
                bounceRoughness
            );


        float bounceG1V =
            ggxVNDFMaskingG1(
                bounceNdotV,
                bounceRoughness
            );


        bounceWeight =
            (
                bounceF *
                multiscatterEnergyCompensation(
                    bounceF0,
                    bounceRoughness
                ) *
                (bounceG / max(bounceG1V, 1.0e-5))
            ) /
            max(
                bounceSpecularProbability,
                1.0e-5
            );
    }


    // =================================================
    // Diffuse continuation
    // =================================================

    else
    {
        float bounceDiffuseProbability =
            max(
                1.0 -
                bounceSpecularProbability,
                1.0e-5
            );


        vec3 bounceKD =
            (
                vec3(1.0) -
                bounceFForChoice
            ) *
            (
                1.0 -
                hitMetallic
            );


        bounceDirection =
            sampleHemisphereCosine(
                hitNormal,
                state
            );


        // Cosine hemisphere：
        //
        // BRDF * NdotL / PDF
        // =>
        // kD * albedo
        bounceWeight =
            (
                bounceKD *
                hitAlbedo
            ) /
            bounceDiffuseProbability;
    }


    // =================================================
    // 与已经确认的 A3-1 保持同一 GI transport 尺度。
    // =================================================

    throughput *=
        bounceWeight *
        BSDF_GI_THROUGHPUT_SCALE;


    currentOrigin =
        hitPos +
        hitNormal *
        RAY_BIAS;


    currentDirection =
        bounceDirection;

#if GLOSSY_SHARC_CONTINUATION
    glossyRoughnessPrev += chooseBounceSpecular ? bounceRoughness : 1.0;
#endif
    glossyConeSpread = max(
        glossyConeSpread,
        chooseBounceSpecular ? clamp(bounceRoughness * 0.35, 0.0, 0.35) : 0.25);

    opaqueContinuationCount +=
        1;


    continue;
}


#if ORION_GLOSSY_GLASS_FIX_S166_OPT
        // =============================================
        // Translucent glass / ice / slime hit (hitMaterialId >= 2.5)
        // Fix: Previously fell through into the water interface block
        // (exitingWater = 3.0 > 1.5 = true, eta = 1.33 TIR > 48.7°,
        // setting insideWater = true in air and bouncing up to 6x on
        // skyscraper curtain walls). Handle as thin dielectric sheet
        // matching rgen_glass_reflection.glsl.
        // =============================================
        if(hitMaterialId >= 2.5)
        {
            accumulatedRadiance += throughput * hitEmission;
            vec3 glassFaceN =
                (dot(hitNormal, currentDirection) > 0.0) ? -hitNormal : hitNormal;
            float glassFaceCos =
                clamp(-dot(currentDirection, glassFaceN), 0.0, 1.0);
            float glassFaceF = min(fresnelSchlickScalar(glassFaceCos, 0.04), 0.08);
            vec3 glassFaceTint = isClearGlassHit(hitState)
                ? vec3(1.0)
                : (glossyAppliedGlassTint
                    ? vec3(1.0)
                    : clamp(hitAlbedo, vec3(0.0), vec3(1.0)));
            glossyAppliedGlassTint = true;
            throughput *= (1.0 - glassFaceF) * glassFaceTint;
            if(max(throughput.r, max(throughput.g, throughput.b)) < 0.02)
            {
                return accumulatedRadiance;
            }
            glossyGlassPassCount += 1;
            currentOrigin = hitPos + currentDirection * 0.002;
            continue;
        }
#endif

        // =============================================
        // Water interface
        //
        // rchit 已确认：
        // 1.0 = Air -> Water
        // 2.0 = Water -> Air
        // =============================================
if(
    waterInterfaceStepCount >=
    MAX_WATER_INTERFACE_STEPS
)
{
    return
        accumulatedRadiance;
}


waterInterfaceStepCount +=
    1;

        hitNormal =
            waterInterfaceNormalForRay(
                hitNormal,
                currentDirection
            );

        bool exitingWater =
            hitMaterialId > 1.5;


        float cosTheta =
            clamp(
                -dot(
                    currentDirection,
                    hitNormal
                ),
                0.0,
                1.0
            );


        float fresnel =
            WATER_F0 +
            (
                1.0 -
                WATER_F0
            ) *
            pow(
                1.0 -
                cosTheta,
                5.0
            );


        float waterChoice =
            rand(
                state
            );


        // =============================================
        // Reflection
        // =============================================

        if(
            waterChoice <
            fresnel
        )
        {
            // 没跨介质：
            //
            // Air -> Water 的界面反射：
            // 仍在 Air。
            //
            // Water -> Air 的界面反射：
            // 仍在 Water。
            insideWater =
                exitingWater;


            currentOrigin =
                hitPos +
                hitNormal *
                RAY_BIAS;


            currentDirection =
                normalize(
                    reflect(
                        currentDirection,
                        hitNormal
                    )
                );


            continue;
        }


        // =============================================
        // Transmission
        // =============================================

        float eta =
            exitingWater
                ? WATER_IOR
                : (1.0 / WATER_IOR);


        vec3 refractedDirection =
            refract(
                currentDirection,
                hitNormal,
                eta
            );


        // Total internal reflection
        if(
            dot(
                refractedDirection,
                refractedDirection
            ) < 1.0e-6
        )
        {
            insideWater =
                exitingWater;


            currentOrigin =
                hitPos +
                hitNormal *
                RAY_BIAS;


            currentDirection =
                normalize(
                    reflect(
                        currentDirection,
                        hitNormal
                    )
                );


            continue;
        }


        // 真正跨介质
        insideWater =
            !exitingWater;


        currentOrigin =
            hitPos -
            hitNormal *
            RAY_BIAS;


        currentDirection =
            normalize(
                refractedDirection
            );
    }


return
    accumulatedRadiance;
}
#endif
// =====================================================
// Explicit reflected sunlight from flat water
//
// Path:
//
// Sun
//   -> horizontal water surface
//   -> specular reflection
//   -> opaque receiver surface
//
// This explicitly samples the specular water path instead
// of waiting for a random GI ray to hit the exact sun path.
// =====================================================
float traceWaterReflectedSun(
    vec3 receiverPos,
    vec3 receiverNormal,
    vec3 sunDirection
)
{
#if WATER_REFLECT_SUN_OPT_V1
    if(sunDirection.y <= 0.02)
    {
        return 0.0;
    }
#endif

    const vec3 WATER_PLANE_NORMAL =
        vec3(0.0, 1.0, 0.0);

    const float WATER_F0 =
        0.0200593;

    // -------------------------------------------------
    // For a flat horizontal mirror:
    //
    // receiver -> virtual sun
    //
    // This ray must hit the water surface if the receiver
    // can receive the reflected sunlight.
    // -------------------------------------------------
    vec3 toWaterDir =
        normalize(
            reflect(
                sunDirection,
                WATER_PLANE_NORMAL
            )
        );

    float receiverNdotL =
        max(
            dot(
                receiverNormal,
                toWaterDir
            ),
            0.0
        );

    // Receiver faces away from reflected light.
    if(receiverNdotL <= 0.0)
    {
        return 0.0;
    }


    // =================================================
    // Receiver -> Water (2026-11-26 Batch V2: inline rayQueryEXT fast-path)
    // =================================================
#if WATER_REFLECT_SUN_OPT_V1
    const float waterReflectMaxDist = 64.0;
#else
    const float waterReflectMaxDist = 10000.0;
#endif

    vec3 waterHitPos = receiverPos;
#ifndef ORION_K2I_COMPOSE_COMPUTE
    {
        rayQueryEXT waterHitQuery;
        #ifdef ORION_RT_STAGE_COUNTERS
        rtCntRayIssued();
        #endif
        rayQueryInitializeEXT(
            waterHitQuery,
            topLevelAS,
            gl_RayFlagsNoneEXT,
            0xcfu,
            receiverPos + toWaterDir * 0.001,
            0.02,
            toWaterDir,
            waterReflectMaxDist
        );
        int waterGuard = 0;
        while(rayQueryProceedEXT(waterHitQuery) && ++waterGuard < 32)
        {
            if(rayQueryGetIntersectionTypeEXT(waterHitQuery, false) ==
               gl_RayQueryCandidateIntersectionTriangleEXT)
            {
                const uint candSbtOff =
                    rayQueryGetIntersectionInstanceShaderBindingTableRecordOffsetEXT(
                        waterHitQuery, false);
                if(candSbtOff == 3u || candSbtOff == 0u || candSbtOff == 1u)
                {
                    rayQueryConfirmIntersectionEXT(waterHitQuery);
                }
            }
        }
        if(rayQueryGetIntersectionTypeEXT(waterHitQuery, true) ==
           gl_RayQueryCommittedIntersectionNoneEXT)
        {
            return 0.0;
        }
        if(rayQueryGetIntersectionInstanceShaderBindingTableRecordOffsetEXT(
               waterHitQuery, true) != 3u)
        {
            return 0.0;
        }

        const uint instanceIdx =
            uint(rayQueryGetIntersectionInstanceCustomIndexEXT(waterHitQuery, true)) +
            uint(rayQueryGetIntersectionGeometryIndexEXT(waterHitQuery, true));
        const uvec4 sectionAddressEntry =
            sectionVertexAddressBuffer.vertexAddresses[instanceIdx];
        const uint64_t rawAddr = packUint2x32(sectionAddressEntry.xy);
        if(rawAddr == 0ul)
        {
            return 0.0;
        }

        const bool indexedQuads = (sectionAddressEntry.w & 1u) != 0u;
        const uint sectionStride = sectionAddressEntry.w & ~1u;
        const uint primitiveId =
            uint(rayQueryGetIntersectionPrimitiveIndexEXT(waterHitQuery, true));
        uint i0;
        uint i1;
        uint i2;
        if(indexedQuads)
        {
            const uint quadBase = (primitiveId >> 1u) * 4u;
            i0 = quadBase;
            if((primitiveId & 1u) == 0u)
            {
                i1 = quadBase + 1u;
                i2 = quadBase + 2u;
            }
            else
            {
                i1 = quadBase + 2u;
                i2 = quadBase + 3u;
            }
        }
        else
        {
            i0 = primitiveId * 3u;
            i1 = i0 + 1u;
            i2 = i0 + 2u;
        }

        const vec3 p0 = glossyLoadVertexPos(rawAddr, sectionStride, i0);
        const vec3 p1 = glossyLoadVertexPos(rawAddr, sectionStride, i1);
        const vec3 p2 = glossyLoadVertexPos(rawAddr, sectionStride, i2);
        vec3 geoNormal = cross(p1 - p0, p2 - p0);
        const float nLen2 = dot(geoNormal, geoNormal);
        if(nLen2 <= 1.0e-12)
        {
            return 0.0;
        }
        geoNormal *= inversesqrt(nLen2);

        // Require Air -> Water horizontal top-facing surface.
        if(geoNormal.y <= 0.5 || dot(geoNormal, toWaterDir) >= 0.0)
        {
            return 0.0;
        }

        const float waterHitT = rayQueryGetIntersectionTEXT(waterHitQuery, true);
        waterHitPos = receiverPos + toWaterDir * (0.001 + waterHitT);

        // =================================================
        // Water -> Sun visibility (inline rayQueryEXT)
        // =================================================
        rayQueryEXT glossSunVisQuery;
        #ifdef ORION_RT_STAGE_COUNTERS
        rtCntRayIssued();
        #endif
        const vec3 glossSunOrigin = waterHitPos + geoNormal * 0.02 + sunDirection * 0.001;
        const float glossSunTMax = overworldRayBoundTMax(glossSunOrigin, sunDirection, 10000.0);
        rayQueryInitializeEXT(
            glossSunVisQuery,
            topLevelAS,
            gl_RayFlagsTerminateOnFirstHitEXT,
            0xcfu,
            glossSunOrigin,
            0.02,
            sunDirection,
            glossSunTMax
        );
        int glossSunVisGuard = 0;
        while(rayQueryProceedEXT(glossSunVisQuery) && ++glossSunVisGuard < 32)
        {
            if(rayQueryGetIntersectionTypeEXT(glossSunVisQuery, false) ==
               gl_RayQueryCandidateIntersectionTriangleEXT)
            {
                const uint candSbtOff =
                    rayQueryGetIntersectionInstanceShaderBindingTableRecordOffsetEXT(
                        glossSunVisQuery, false);
                if(candSbtOff != 2u && candSbtOff != 3u)
                {
                    rayQueryConfirmIntersectionEXT(glossSunVisQuery);
                }
            }
        }
        if(rayQueryGetIntersectionTypeEXT(glossSunVisQuery, true) !=
           gl_RayQueryCommittedIntersectionNoneEXT)
        {
            return 0.0;
        }
    }
#else
    return 0.0;
#endif


    // =================================================
    // 2026-10-19 reflected caustics (ceiling "wave light")
    //
    // The flat-mirror path above decides **whether** this
    // receiver sees the sun at all; the host's forward-
    // rasterised map (same FFT slopes, reflect(-sun, n))
    // supplies **how much** the wavy surface concentrates
    // it.  The map is keyed by the water source point, so
    // the pattern is world-anchored and camera-independent
    // — the same convention as the refracted map (binding 69).
    //
    // Flat water = 1 (no change).  Uncovered texels stay 0
    // and must read as "unperturbed", hence the > 0 test.
    // =================================================
    // 2026-11-20 Remix 核心对齐：Remix 的反射瓣只吃场景辐亮度，**不采焦散图**
    //（translucent_surface_material_interaction.slangh 的
    // CalcSpecularReflectionSample 没有任何 caustic 输入）。这里原来的
    // 1 + (d-1)*4（clamp 到 6）在掠射 F≈1 时会把波纹打成过曝白斑，
    // 且新泼溅图的 floor=0.20 会让平坦水面落进"负增益"档（黑洞）。
#ifndef WATER_REFLECT_CAUSTIC_ENABLED
#define WATER_REFLECT_CAUSTIC_ENABLED 0
#endif
#ifndef WATER_REFLECT_CAUSTIC_WAVE_MOD
#define WATER_REFLECT_CAUSTIC_WAVE_MOD 1
#endif
    float reflectedCausticGain = 1.0;
#if WATER_REFLECT_CAUSTIC_WAVE_MOD && !defined(ORION_K2I_COMPOSE_COMPUTE)
    if(cam.waterFftParams.y > 0.0 && cam.waterFftParams2.w > 0.5)
    {
        const float tileP = max(cam.waterFftParams.x, 1.0e-3);
        const float waveT = uintBitsToFloat(cam.padding) * clamp(cam.waterFftParams.w, 0.0, 4.0);
        const vec2 drift = -windDirXZ() * 0.0629 * waveT;
        const vec2 cUv = waterHitPos.xz / tileP + drift;
        const vec2 cUv2 = vec2(
            cUv.x * 0.8910 - cUv.y * 0.4540,
            cUv.x * 0.4540 + cUv.y * 0.8910
        ) * 2.35 - drift * 1.3;
        const float cLod = clamp(log2(max(length(receiverPos - waterHitPos) * 0.35, 1.0)), 0.0, 2.5);
        const float c1 = textureLod(waterCausticMap, cUv, cLod).r;
        const float c2 = textureLod(waterCausticMap, cUv2, cLod).r;
        const float waveNet = pow(max(c1 * 0.65 + c2 * 0.55, 0.0), 1.30);
        reflectedCausticGain = clamp(0.45 + waveNet * 1.15, 0.35, 3.0);
    }
#endif


    // =================================================
    // Fresnel reflection
    // =================================================
    float waterCosTheta =
        clamp(
            dot(
            WATER_PLANE_NORMAL,
            sunDirection
            ),
            0.0,
            1.0
        );

    float waterFresnel =
        WATER_F0 +
        (
            1.0 -
            WATER_F0
        ) *
        pow(
            1.0 -
            waterCosTheta,
            5.0
        );


    return
        receiverNdotL *
        waterFresnel *
        reflectedCausticGain;
}
