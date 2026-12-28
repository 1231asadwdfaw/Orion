// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// ===========================================================================
// Shared water wave field.
//
// 水面形态由**波方程场单独决定**：
//   · water_sim.comp 的常驻风源 + 交互脉冲 → 波高/速度场（RGBA16F 双缓冲）
//   · 本文件只负责把该场转成光学斜率（waterInteractionSlope）
// 这与参考 HPWater 的机制一致（HPWaterFluidDynamics.cs：没有解析波带、没有风场，
// 只有一套波方程场 + 外部波源；HPWaterFluidHeightToNormal 就是同一套中心差分）。
//
// **契约更新（2026-11-15）**：原"不要再往这里加解析波带"由用户显式解除 ——
// 本文件新增 waterFftMicroSlope（程序化微波细法线层，FFT Nyquist 之下的着色
// 细节）。被删除的 Gerstner 长波带/域扭曲**不因此复活**：那两层仍然删着，
// 需要时按波方程场重新接靶（见 docs/decisions/water-wave-field.md）。
// GUI 的「波长倍率 / 主波向 / 涌浪陡度 / 波峰扭曲」与解析焦散目前没有作用对象，
// 需要这两层时按波方程场重新接靶，而不是把删除的东西加回来。
// 删除清单与副作用见 docs/decisions/water-wave-field.md
//
// Include this AFTER `cam` (CameraProperties) is declared: the field reads
// cam.waterSim*.
// ===========================================================================

// 2026-11-21 统一风场：风向 helper（本文件的全部宿主 TU 都已满足上面的 cam 契约）。
#include "wind_common.glsl"

#ifndef WATER_WAVE_FIELD_NO_DESCRIPTORS
layout(binding = 33, set = 0) uniform sampler2DArray waterSimulationState;

layout(binding = 59, set = 0) uniform sampler2DArray waterFftSlope;
#endif
#if !defined(WATER_WAVE_FIELD_NO_DESCRIPTORS)
#define WATER_WAVES_FFT_SWELL 1
#define WATER_FFT_DETAIL_TILE 32.0
#endif


#define WATER_INTERACTION_WAVES 1



#if 0

// ---------------------------------------------------------------------------
// 逐波常量哈希（ROUTE A / ROUTE B **共用**，故放在后端 #if 之外）。
// 把波序号位混成 4 个独立 [0,1) 随机数。整数位混（见 sun_shadow.glsl 的
// sunShadowJitter 同族）⇒ 零 SFU；这些量与采样点无关（每像素恒定），所以放在逐波
// 循环里也不会有额外负担。
// ---------------------------------------------------------------------------
vec4 waterFbmWaveRandom(uint index)
{
    uint hash = index * 747796405u + 2891336453u;
    hash ^= hash >> 16;
    hash *= 0x7feb352du;
    hash ^= hash >> 15;
    hash *= 0x846ca68bu;
    hash ^= hash >> 16;
    const vec2 first = vec2(
        float(hash & 0xffffu), float((hash >> 16) & 0xffffu)) / 65535.0;

    uint hash2 = hash * 2246822519u + 3266489917u;
    hash2 ^= hash2 >> 16;
    hash2 *= 0x7feb352du;
    hash2 ^= hash2 >> 15;
    hash2 *= 0x846ca68bu;
    hash2 ^= hash2 >> 16;
    const vec2 second = vec2(
        float(hash2 & 0xffffu), float((hash2 >> 16) & 0xffffu)) / 65535.0;

    return vec4(first, second);
}



const float WATER_DIRROT_GOLDEN = 2.39996323;
const float WATER_DIRROT_COS = -0.73736888;
const float WATER_DIRROT_SIN =  0.67549029;
vec2 waterDirRotWaveSlopeCapped(vec2 worldXZ, float amplitude, int octaveCap)
{
    const float lambdaMax = clamp(cam.waterWaveShapeParams.x, 1.0, 8.0);
    const float drag = clamp(cam.waterWaveShapeParams.y, 0.0, 1.5);
    const int count =
        clamp(int(cam.waterWaveShapeParams.z + 0.5), 1, min(max(octaveCap, 1), 16));
    const float band = clamp(cam.waterWaveShapeParams.w, 2.0, 32.0);

    const float speedMul = clamp(cam.waterFftParams.w, 0.0, 4.0);
    const int steepInt = clamp(int(clamp(cam.waterFftParams.z, 0.0, 3.0) + 1.5), 1, 4);
    const float waveTime = uintBitsToFloat(cam.padding) * speedMul;

    const float dirRad = radians(cam.waterFftParams2.x);
    const float dirCos = cos(dirRad);
    const float dirSin = sin(dirRad);
    const vec2 p = mat2(dirCos, -dirSin, dirSin, dirCos) * worldXZ;

    const vec2 lodOrigin = cam.waterSimSurfaceAndOrigin.yz;
    const float lodDistance = length(worldXZ - lodOrigin);
    const float minWavelength =
        mix(0.30, 2.0, smoothstep(24.0, 96.0, lodDistance));
    const float kCap = 6.28318531 / minWavelength;

    const float kMin = 6.28318531 / lambdaMax;
    const float log2Band = log2(band);
    const float spectralBeta = 0.8;

    vec2 grad = vec2(0.0);
    vec2 warp = vec2(0.0);
    vec2 dirVec = vec2(1.0, 0.0);

    for(int w = 0; w < count; ++w)
    {
        const vec4 r = waterFbmWaveRandom(uint(w));

        const float q = log2Band * r.z;
        const float k = kMin * exp2(q);
        if(k > kCap) continue;

        dirVec = vec2(
            WATER_DIRROT_COS * dirVec.x - WATER_DIRROT_SIN * dirVec.y,
            WATER_DIRROT_SIN * dirVec.x + WATER_DIRROT_COS * dirVec.y
        );
        const vec2 dir = dirVec;

        const float amp = exp2(-spectralBeta * q);
        const float omega = sqrt(9.8 * k);

        const float x =
            k * dot(dir, p + warp) + waveTime * omega + r.w * 6.28318531;
        const float u = 0.5 * (sin(x) + 1.0);

        float sharp = 1.0;
        if(steepInt >= 2) sharp *= u;
        if(steepInt >= 3) sharp *= u;
        if(steepInt >= 4) sharp *= u;

        const float dH = amp * float(steepInt) * k * sharp * cos(x);
        grad += dir * dH;
        warp += dir * (dH * amp * drag);
    }

    return grad * (amplitude * 0.0621 / sqrt(float(count)));
}
#endif


// pcg2d 格点哈希：uvec2 → uint，已知好的廉价混洗（乘加+移位，零 SFU）。
float waterSundialHash(ivec2 lattice)
{
    uvec2 v = uvec2(lattice);
    v = v * 1664525u + 1013904223u;
    v.x += v.y * 1664525u;
    v.y += v.x * 1664525u;
    v ^= v >> 16u;
    v.x += v.y * 1664525u;
    v.y += v.x * 1664525u;
    v ^= v >> 16u;
    return float(v.x ^ v.y) / 4294967296.0;
}

// 平滑 value noise（noisetex 的替身）：返回 (值, ∂/∂纹素x, ∂/∂纹素y)。
// 插值权重 f²(3−2f) 与参考 textureGather 手写插值同式；解析梯度省掉 4 次额外取样。
vec3 waterSundialValueNoise(ivec2 cell, vec2 f)
{
    const float v00 = waterSundialHash(cell);
    const float v10 = waterSundialHash(cell + ivec2(1, 0));
    const float v01 = waterSundialHash(cell + ivec2(0, 1));
    const float v11 = waterSundialHash(cell + ivec2(1, 1));
    const vec2 wgt = f * f * (3.0 - 2.0 * f);
    const float value = mix(mix(v00, v10, wgt.x), mix(v01, v11, wgt.x), wgt.y);
    const vec2 dw = 6.0 * f * (1.0 - f);
    return vec3(
        value,
        ((v10 - v00) * (1.0 - wgt.y) + (v11 - v01) * wgt.y) * dw.x,
        ((v01 - v00) * (1.0 - wgt.x) + (v11 - v10) * wgt.x) * dw.y
    );
}

// gerstnerApproxWaveDerivative 的逐字转写（常数与运算顺序同参考）：
// 返回该层剖面在 coord 空间的 2D 导数。
vec2 waterSundialProfileDeriv(vec2 coord, float steepness)
{
    const float PI = 3.14159265;
    const float waveSmoothness = 1.0 - 0.7 * steepness;
    const float curveOffset1 = (1.0 - waveSmoothness) / PI;
    const float curveOffset2 = pow(curveOffset1, 1.0 / waveSmoothness);
    const float coordScale = PI / (pow(1.0 + curveOffset2, waveSmoothness) - curveOffset1);

    const vec2 noiseCoord = coord * (0.003 * 64.0) + 0.5;
    const ivec2 noiseCell = ivec2(floor(noiseCoord));
    const vec3 n = waterSundialValueNoise(noiseCell, noiseCoord - vec2(noiseCell));
    vec2 noiseDerv = n.yz * (0.003 * 64.0 * 6.0);
    noiseDerv.x += 1.0;

    const float x =
        fract(coord.x * (0.5 / PI) + n.x * (6.0 * 0.5 / PI)) * 2.0 - 1.0;
    const float power = pow(abs(x) + curveOffset2, waveSmoothness - 1.0);
    return sin(coordScale * power * (abs(x) + curveOffset2) - coordScale * curveOffset1)
        * (x < 0.0 ? -coordScale : coordScale)
        / PI * noiseDerv * waveSmoothness * power;
}

vec2 waterSundialWaveSlopeCapped(vec2 worldXZ, float amplitude, int octaveCap)
{
    const float lambdaMax = clamp(cam.waterWaveShapeParams.x, 1.0, 8.0);
    const int layers =
        clamp(int(cam.waterWaveShapeParams.z + 0.5), 1, min(max(octaveCap, 1), 16));
    const float steepness = clamp(cam.waterFftParams.z * (1.0 / 3.0), 0.0, 1.0);
    const float speedMul = clamp(cam.waterFftParams.w, 0.0, 4.0);
    const float waveTime = uintBitsToFloat(cam.padding) * speedMul;
    const float waveScale = lambdaMax * (1.0 / 3.6);
    const float waveHeight = 0.9 * amplitude;

    const float dirRad = radians(cam.waterFftParams2.x);
    const float dirCos = cos(dirRad);
    const float dirSin = sin(dirRad);

    const mat2 goldenRotate =
        mat2(-0.73736888, 0.67549029, -0.67549029, -0.73736888);
    const mat2 layerRotation = mat2(1.4) * mat2(
        goldenRotate[0].x, goldenRotate[1].x,
        goldenRotate[0].y, goldenRotate[1].y);
    mat2 normalRotation = transpose(goldenRotate) * mat2(32.0);

    const float speed = 2.0 * waveTime;
    vec2 coord = mat2(dirCos, -dirSin, dirSin, dirCos) * (worldXZ / waveScale);

    vec2 totalNormal = vec2(0.0);
    float currentWeight = 1.0;
    for(int i = 0; i < layers; ++i)
    {
        coord = goldenRotate * coord;
        totalNormal += normalRotation * (currentWeight *
            waterSundialProfileDeriv(coord - vec2(speed, 0.0), steepness));
        normalRotation *= layerRotation;
        currentWeight *= 0.6;
        coord *= 1.4;
    }
    const float totalWeight = (1.0 - 0.6) / (1.0 - pow(0.6, float(layers)));
    return totalNormal * (totalWeight * 0.5) *
        (0.2 * waveHeight / (32.0 * waveScale));
}

#if WATER_WAVES_FFT_SWELL
// 2026-10-18 远海走样修复（方案 A）：斜率图带 mip 链，按屏幕足迹取级。
// 斜率在**光线追踪阶段**采样，texture() 的隐式 LOD 在 RT 里未定义，故必须显式
// 传 LOD。本函数把"该水面点的每像素世界足迹"换算成纹素倍数并取 log2：
//   projScale   = gl_LaunchSizeEXT.y / (2·tan(fov/2))，由 RT 调用方传（仿 voxyLodMip）；
//                 compute 无 gl_LaunchSizeEXT ⇒ 传 <= 0，退化为 level 0（改动前行为）；
//   rayDistance = 光线命中距离（RT 的 gl_HitTEXT）或相机距离近似；
//   noV         = 视线与竖直方向的夹角余弦（掠射时足迹拉长，取更大的 mip）。
float waterFftSlopeLodFromProj(vec3 surfacePos, float rayDistance, float projScale)
{
    if(projScale <= 0.0)
    {
        return 0.0;
    }
    const float tilePeriod = max(cam.waterFftParams.x, 1.0e-3);
    // 纹素 = tile 周期 / WATER_FFT_N（2026-11-15 起 512；与宿主 static_assert 同步）。
    const float texelWorld = tilePeriod / 512.0;
    vec3 toCam = surfacePos - cam.viewInverse[3].xyz;
    float dist = max(length(toCam), 1.0e-3);
    float noV = max(abs(toCam.y) / dist, 0.04);
    float worldPerPixel = max(rayDistance, 1.0e-3) / (projScale * noV);
    return clamp(log2(max(worldPerPixel / texelWorld, 1.0e-4)), -8.0, 9.0);
}

// ── 2026-11-20 波面重构 v2：多级 cascade，去掉扭曲与旋转 ────────────────
//
// v1 那版做了两件"网上主流实现都不做"的事，观感也确实是它们造成的：
//
//   · **域扭曲**（拿噪声梯度推采样坐标）：FFT 涌浪是严格周期的，扭曲只是把
//     周期场再揉一遍 —— 揉出来的波峰形状不像水，还按周期地把缝/褶皱送到
//     瓦片边界上。
//   · **同谱异尺度 + 旋转的第二层**：同一份 Phillips 谱按 0.4351 倍周期、
//     31.7° 旋转再采一次。同谱 ⇒ 同一组波峰以两个尺寸同时出现（非物理，会
//     打出节拍感）；异向 ⇒ 交叉浪网。两者叠加就是"更怪"的来源。
//
// 主流 FFT 水体是怎么做的（本次直接照这个结构，不再自由发挥）：
//
//   · Crest（wave-harmonic/crest，`FFTSpectrum.compute`）：**多级 cascade**，
//     每级一张 256² 图覆盖不同面积，且注释写明"不是最大级就只保留自己的波段，
//     **按波段切分、互不重叠**"；远处的细节靠 LOD 收缩。
//   · Mozobo/Ocean-Simulation（Unity URP 的 JONSWAP+TMA FFT）：README 直接
//     写"单体 cascade 必然看得见 tiling（尤其从高处俯视）"，解法就是**多级
//     cascade 各跑一段波长再混合**，并建议上限 4 级。
//   · Unity HDRP Water System：Swell 两级 + Ripple 一级，同样按波段分。
//
// 我们这张图本来就已经是两级 cascade（宿主一次 finalize 出两个通道）：
//   `.rg` = 长波级（平铺 128 格，谱覆盖 ~1.3~40 格）
//   `.ba` = 短波级（平铺 32 格，谱覆盖 ~0.3~8 格，宿主的 detail band）
// 所以正确做法不是再造一层，而是：
//   ① 两级都按**同一风向**采样（谱里的 wind 方向本来就是同一个，
//      不旋转 —— 真实海面所有尺度都朝同一个风向排列）；
//   ② 权重按"短波级主导、长波级压住"重新配平：重复感来自长波级，
//      把它压到辅助位就基本看不住，同时短波级把水面撑住；
//   ③ 两级各自只保留自己的漂移相位，不再做任何坐标变形。
//
// 平静化：总增益 0.62，长波级 0.45 / 短波级 0.90。
// 成本：水面像素仍是 2 次 textureLod（和改动前一样，比 v1 少一次）。
//
// 回退：WATER_FFT_CASCADE_BALANCE = 0 逐位回旧档（等权重、满增益）。
#ifndef WATER_FFT_CASCADE_BALANCE
#define WATER_FFT_CASCADE_BALANCE 1
#endif
// 长波级权重：重复感的唯一来源，压到 0.45 就是"看得见浪、看不住格"。
const float WATER_FFT_SWELL_WEIGHT = 0.45;
// 短波级权重：撑住水面的主结构。
const float WATER_FFT_DETAIL_WEIGHT = 0.90;
// 总增益：海况默认从"中浪"降到"微风"。
const float WATER_FFT_TOTAL_GAIN = 0.62;

// Layer 1 shares the exact world phase of the long-wave slope.
vec4 waterSwellMoments(vec2 xz, float lod)
{
    float timeSec = uintBitsToFloat(cam.padding) * clamp(cam.waterFftParams.w, 0.0, 4.0);
    vec2 uv = fract(xz / max(cam.waterFftParams.x, 1e-3) - windDirXZ() * 0.0629 * timeSec);
    return textureLod(waterFftSlope, vec3(uv, 1.0), clamp(lod, 0.0, 9.0));
}


// RG = accumulated coverage and fresh breaking. Filter coverage, not the
// Jacobian: averaging compression before thresholding loses distant breakers.
vec2 waterFoamField(vec2 p, float lod, float dist)
{
    if(cam.waterFftParams.y <= 0.0 || textureSize(waterFftSlope,0).z < 3) return vec2(0);
    float tile = max(cam.waterFftParams.x, 0.001);
    float smallTile = tile >= 24.0 ? 16.0 : WATER_FFT_DETAIL_TILE;
    vec2 drift = windDirXZ() * 0.0629 * uintBitsToFloat(cam.padding) * clamp(cam.waterFftParams.w,0.0,4.0);
    float level = max(lod, log2(max(dist / 64.0, 1.0)));
    float farBlend = smoothstep(256.0,1024.0,dist);
    vec2 swell = textureLod(waterFftSlope, vec3(fract(p/tile-drift),2),
                            mix(clamp(level,0.0,9.0),9.0,farBlend)).rg;
    vec2 detail = textureLod(waterFftSlope, vec3(fract(p/smallTile-drift*1.45),2),
                             mix(clamp(level+log2(tile/smallTile),0.0,9.0),9.0,farBlend)).ba;
    swell *= smoothstep(0.0,1.4,cam.waterFftParams2.z);
    detail *= smoothstep(0.0,2.0,cam.waterFftParams2.x);
    return swell + (1.0-swell)*detail*vec2(0.24,0.32);
}


// horizonFade = HORIZON_WAVE_FADE = 1 − exp(−4·|NoV|)，由调用方按
// 相机→水面的视线与竖直方向的夹角算好传入（NoV = 该夹角的余弦 = |viewDir.y|）。
// waveLod = 上面算好的 mip 级（0 = 最清，8 = 最糊）。
vec2 waterFftSwellSlope(vec2 worldXZ, float horizonFade, float waveLod)
{
    const float tilePeriod = max(cam.waterFftParams.x, 1.0e-3);
    // 两级 cascade 共用同一个时间与同一个漂移相位基准，方向不拆开：
    // 2026-11-21 统一风场：FFT 谱风向已改由 push 下发（windDirXZ 同源角度），
    // 这个采样漂移也转到同一风向（uv += drift ⇒ 图形朝 −drift 移动，取 −dir
    // 让附加平流顺风走）；模长保持 0.0629（原 |(-0.055,0.031)|），仅旋转。
    // 与 rgen_water_caustics.glsl 的 causticDrift 必须逐位同源。
    float waveTime = uintBitsToFloat(cam.padding) *
        clamp(cam.waterFftParams.w, 0.0, 4.0);
    vec2 drift = -windDirXZ() * 0.0629 * waveTime;

    // 长波级（128 格）：谱的低频段。
    vec2 uvSwell = fract(worldXZ / tilePeriod + drift);
    vec2 swellSlope =
        textureLod(waterFftSlope, vec3(uvSwell, 0.0), clamp(waveLod, 0.0, 9.0)).rg;

    // 短波级：新波面模式（tilePeriod >= 24）用 16m 形成精确 2:1 级联（零接缝、去 10m 重复）；
    // 经典原版（tilePeriod < 24）保持原 32m 级联不变。
    const float activeDetailTile = (tilePeriod >= 24.0) ? 16.0 : WATER_FFT_DETAIL_TILE;
    const float detailLod = clamp(
        waveLod + log2(max(tilePeriod / activeDetailTile, 1.0e-4)),
        0.0,
        9.0);
    vec2 detailUv = fract(worldXZ / activeDetailTile + drift * 1.45);
    vec2 detailSlope =
        textureLod(waterFftSlope, vec3(detailUv, 0.0), detailLod).ba;

#if WATER_FFT_CASCADE_BALANCE
    // 2026-11-20：权重改由 GUI 驱动（设置页「涌浪权重 / 短波权重」）：
    //   cam.waterFftParams2.z = 长波级（原 swellGain 车道）
    //   cam.waterFftParams2.x = 短波级（原 windDirection 车道）
    // 0 = 宿主没写这条车道（旧 DLL）⇒ 回落成本文件的出厂常量。
    float swellWeight = cam.waterFftParams2.z;
    if(swellWeight <= 0.0)
    {
        swellWeight = WATER_FFT_SWELL_WEIGHT;
    }
    float detailWeight = cam.waterFftParams2.x;
    if(detailWeight <= 0.0)
    {
        detailWeight = WATER_FFT_DETAIL_WEIGHT;
    }
    // The projected mip already filters unresolved slopes. Preserve the
    // resolved swell at grazing angles without reviving short-wave aliasing.
    // Smooth max(horizonFade, 0.50) over [0.38, 0.62].
#ifndef WATER_KEEP_DISTANT_SWELL
#define WATER_KEEP_DISTANT_SWELL 1
#endif
#if WATER_KEEP_DISTANT_SWELL
    float blendWidth = max(0.12 - abs(horizonFade - 0.50), 0.0);
    float swellFade = max(horizonFade, 0.50) + blendWidth * blendWidth / 0.48;
    // Retain only resolved detail at grazing angles. The projected mip
    // still removes subpixel waves, including the entire band at the horizon.
    float detailFade = horizonFade + 0.25 * (1.0 - smoothstep(0.0, 0.55, horizonFade));
    return (swellSlope * (swellWeight * swellFade) +
            detailSlope * (detailWeight * detailFade)) * WATER_FFT_TOTAL_GAIN;
#else
    return (swellSlope * swellWeight + detailSlope * detailWeight)
        * (WATER_FFT_TOTAL_GAIN * horizonFade);
#endif
#else
    return (swellSlope + detailSlope) * horizonFade;
#endif
}

// Short wind ripples. Differentiate a compact 2D simplex kernel directly:
// d(w^4 * dot(g,r)) = w^3 * (w*g - 8*r*dot(g,r)). No texture reads.
vec2 waterRippleCorner(ivec2 cell, vec2 r)
{
    float x = 2.0 * waterSundialHash(cell) - 1.0;
    vec2 g = vec2(x - floor(x + 0.5), abs(x) - 0.5);
    float w = max(0.5 - dot(r, r), 0.0);
    return (w * w * w) * (w * g - (8.0 * dot(g, r)) * r);
}

vec2 waterRippleGradient(vec2 p)
{
    const float F = 0.366025404;
    const float G = 0.211324865;
    vec2 cell = floor(p + (p.x + p.y) * F);
    vec2 a = (p - cell) + (cell.x + cell.y) * G;
    ivec2 offset = a.x > a.y ? ivec2(1,0) : ivec2(0,1);
    ivec2 c = ivec2(cell);
    return waterRippleCorner(c, a)
         + waterRippleCorner(c + offset, a - vec2(offset) + G)
         + waterRippleCorner(c + ivec2(1), a - (1.0 - 2.0 * G));
}

vec2 waterFftMicroSlope(vec2 worldXZ, float waveLod)
{
    float amplitude = cam.waterFftParams.y;
    float footprint = exp2(waveLod) * (cam.waterFftParams.x / 512.0);
    if(amplitude <= 0.0 || footprint >= 0.18) return vec2(0.0);

    float speedMul = clamp(cam.waterFftParams.w, 0.0, 4.0);
    float waveTime = uintBitsToFloat(cam.padding) * speedMul;
    vec2 wind = windDirXZ();
    mat2 basis = mat2(wind, vec2(-wind.y, wind.x));
    vec2 local = transpose(basis) * worldXZ;
    // Crests are longer across the wind. Apply the transpose Jacobian
    // to each derivative before mixing it with the world-space FFT slope.
    vec2 axis = vec2(1.0, 0.44);
    vec2 p = (local - vec2(0.34, 0.0) * waveTime) * (axis / 0.40);
    vec2 broad = axis * waterRippleGradient(p);
    float resolved = 1.0 - smoothstep(0.045, 0.18, footprint);
    vec2 total = broad * (3.25 * resolved);
    if(footprint < 0.082)
    {
        // A slightly oblique, slower band breaks up long straight highlights.
        mat2 crossWind = mat2(0.96, 0.28, -0.28, 0.96);
        vec2 narrow = vec2(1.0, 0.62);
        vec2 q = (transpose(crossWind) * local - vec2(0.21, 0.0) * waveTime)
               * (narrow / 0.18) + vec2(17.2, 53.7);
        float fine = 1.0 - smoothstep(0.022, 0.082, footprint);
        total += crossWind * (narrow * waterRippleGradient(q)) * (1.65 * fine);
    }
    total = basis * total;
    // Same gust clock as the foliage, applied only to resolved micro waves.
#ifndef WATER_WIND_MICRO
#define WATER_WIND_MICRO 1
#endif
    float rippleGain = 1.0;
#if WATER_WIND_MICRO
    float gust = windGust();
    if(gust > 0.001 && speedMul > 0.0)
    {
        float gustPatch = windGustField(worldXZ, uintBitsToFloat(cam.padding));
        rippleGain += gust * min(windStrength(), 1.5) * (gustPatch - 0.38);
    }
#endif
    return total * (amplitude * rippleGain);
}
#endif
// ---------------------------------------------------------------------------
// 自然波面入口：调用点（rchit / rgen）契约不变。实现见下 —— 有描述符（可见水面）
// 走 FFT 涌浪；无描述符（体积光波闪）走解析细波层。
// 旧注释"解析波面已删、返回零斜率"描述的是更早的占位实现，已不适用。
// out 参数 cameraDistance 恒写 0：调用方按 0 的语义工作。
// ---------------------------------------------------------------------------
// 2026-10-06 近水掉帧降本：带八度封顶的变体。无封顶的同名入口是所有既有调用点的
// 行为契约，逐位不变。
// 2026-10-15 退役：本函数原是一条 `#if/#elif` 后端天梯（DIRROT/GUNNELL/FBM/AFL/
//   NOISE/SEASCAPE/FFT）。用户定调"全删，只留 ROUTE C" ⇒ 天梯收成 ROUTE C
//   + FFT 涌浪层；其余分支的源码已从本文件移除（回退靠 git 历史）。
// 2026-10-17：可见水面定档 FFT 涌浪，ROUTE C 整体 `#if 0` 屏蔽；
// 无描述符消费者改走解析细波层（见下面的 #else 分支）。
vec2 waterNaturalWaveGradientCapped(
    vec2 worldXZ,
    out float cameraDistance,
    int octaveCap,
    float horizonFade,
    float waveLod
)
{
    cameraDistance = 0.0;

    const float amplitude = cam.waterFftParams.y;
    if(amplitude <= 0.0)
    {
        return vec2(0.0);
    }

#if WATER_WAVES_FFT_SWELL
    return waterFftSwellSlope(worldXZ, horizonFade, waveLod);
#else
    return waterSundialWaveSlopeCapped(worldXZ, amplitude, octaveCap);
#endif
}

const int WATER_WAVE_FULL_OCTAVE_CAP = 16;

vec2 waterNaturalWaveGradient(vec2 worldXZ, out float cameraDistance, float horizonFade, float waveLod)
{
    vec2 slope = waterNaturalWaveGradientCapped(
        worldXZ,
        cameraDistance,
        WATER_WAVE_FULL_OCTAVE_CAP,
        horizonFade,
        waveLod
    );
// 2026-12-14 HPWater 液态波面重做：关闭无条件叠在近景的 Simplex 碎噪微纹层
// （此前 0.40m/0.18m 系数 3.25+1.65 会把所有波面糊成磨砂塑料膜）。回退：置 1。
#ifndef WATER_LEGACY_MICRO_NOISE
#define WATER_LEGACY_MICRO_NOISE 0
#endif
#if WATER_WAVES_FFT_SWELL && WATER_LEGACY_MICRO_NOISE
    slope += waterFftMicroSlope(worldXZ, waveLod);
#endif
    return slope;
}

// ===========================================================================
// 波面混合 —— 参考的 HPWaterFluidWorldNormalBlend 是"XZ 相加、Y 相乘"：
//     float2 xz = n1.xz + n2.xz;  float y = n1.y * n2.y;  normalize(xz.x, y, xz.y)
// 这里给出它在**斜率空间**的精确等价（免去来回换法线，只要 2 次 sqrt）：
//   a = sqrt(1+|g1|²)、b = sqrt(1+|g2|²) ⇒ N1=(g1/a, 1/a)、N2=(g2/b, 1/b)
//   blended ∝ (g1/a + g2/b, 1/(ab)) ⇒ slope = g1·b + g2·a  （Y 分量恒为 1）
// 语义：两波叠加处比"直接相加"更陡、更集中（参考的观感）。
// mode=0 ⇒ 逐位旧档（直接相加）。旋钮：cam.waterWaveParams.z。
// 注：自然波面删除后，这里退化为"交互场单独成形"（slope0 恒为 0）。
// ===========================================================================
vec2 waterBlendWaveSlopes(vec2 slope0, vec2 slope1, float mode)
{
    if(mode < 0.001)
    {
        return slope0 + slope1;
    }
    float a = sqrt(1.0 + dot(slope0, slope0));
    float b = sqrt(1.0 + dot(slope1, slope1));
    vec2 blended = slope0 * b + slope1 * a;
    return mix(slope0 + slope1, blended, clamp(mode, 0.0, 1.0));
}

// 波面混合模式的集中读取（消费点不必各自 clamp；0 = 旧档）。
float waterWaveBlendMode()
{
    return clamp(cam.waterWaveParams.z, 0.0, 1.0);
}

// Persistent Eclipse-style interaction field.  The physical water plane is
// unchanged; only its optical normal receives the stored height slope.
//
// `stateAndBorderMask` receives the simulation-active flag times the window
// border fade.  Elevation gating is left to the caller because the closest-hit
// path keys it off the surface it is shading, while the caustic path keys it
// off the water surface the camera ray entered.
vec2 waterInteractionSlope(vec2 worldXZ, out float stateAndBorderMask)
{
    stateAndBorderMask = 0.0;

#if !WATER_INTERACTION_WAVES || defined(WATER_WAVE_FIELD_NO_DESCRIPTORS)
    return vec2(0.0);
#else
    float worldTexel = cam.waterSimSurfaceAndOrigin.w;
    if(cam.waterSimState.y == 0u || worldTexel <= 0.0 || cam.waterWaveParams.y <= 0.0)
    {
        return vec2(0.0);
    }

    vec2 simulationUV =
        (worldXZ - cam.waterSimSurfaceAndOrigin.yz) /
        (worldTexel * 512.0);
    vec2 simulationBorder = smoothstep(
        vec2(0.0), vec2(0.12), simulationUV
    ) * (1.0 - smoothstep(
        vec2(0.88), vec2(1.0), simulationUV
    ));
    stateAndBorderMask = simulationBorder.x * simulationBorder.y;
    if(stateAndBorderMask <= 0.0)
    {
        return vec2(0.0);
    }

    float stateLayer = float(cam.waterSimState.x);
    vec2 uvStep = vec2(1.0 / 512.0);
    float heightLeft = texture(
        waterSimulationState,
        vec3(simulationUV - vec2(uvStep.x, 0.0), stateLayer)
    ).r;
    float heightRight = texture(
        waterSimulationState,
        vec3(simulationUV + vec2(uvStep.x, 0.0), stateLayer)
    ).r;
    float heightDown = texture(
        waterSimulationState,
        vec3(simulationUV - vec2(0.0, uvStep.y), stateLayer)
    ).r;
    float heightUp = texture(
        waterSimulationState,
        vec3(simulationUV + vec2(0.0, uvStep.y), stateLayer)
    ).r;

    float calibration = clamp(cam.waterWaveParams.x, 0.0, 1.0);
    float strength = clamp(cam.waterWaveParams.y, 0.0, 2.0);
    // Boost faint wakes before compression, preserving the 0.85 slope limit.
    float interactionScale = 1.8 * mix(0.19, 0.5, calibration) * strength;
    vec2 tilt = vec2(heightRight - heightLeft, heightUp - heightDown) *
        (interactionScale / max(worldTexel, 1.0e-4));
    // Lift faint returning rings without turning a fresh impact into a mirror wall.
    return tilt * (1.70 * inversesqrt(1.0 + 4.0 * dot(tilt, tilt)));
#endif
}
