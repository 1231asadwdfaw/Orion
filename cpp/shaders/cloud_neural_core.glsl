#ifndef CLOUD_NC_CORE_GLSL
#define CLOUD_NC_CORE_GLSL

// Orion v5 Froxel Neural Light Field Cloud Core (2026-12-02).
// Advisor P0-2 photorealistic density field + Frustum-Aligned Froxel mapping.
// Requires camera_ubo.glsl (`cam`) and wind_common.glsl to be included prior.
// ZERO local arrays (`funcArr=0`).

const float NC_PI = 3.14159265359;
const float NC_INV_4PI = 0.07957747155;
const float NC_PLANET_RADIUS = 6360000.0;
const float NC_WEATHER_TILE = 40000.0;
const float NC_BASE_TILE = 7200.0;
const float NC_DETAIL_TILE = 1350.0;
const int NC_CLIP_XZ = 96;
const int NC_CLIP_Y  = 24;
const float NC_CLIP_V0 = 180.0; // Cascade 0: 96*180 = 17280 m (+/- 8.64 km)
const float NC_CLIP_V1 = 640.0; // Cascade 1: 96*640 = 61440 m (+/- 30.72 km)
const int NC_RES_XZ = 48;
const int NC_RES_Y  = 12;
const float NC_RES_V0 = 360.0;  // 48*360 = 17280 m
const float NC_RES_V1 = 1280.0; // 48*1280 = 61440 m
const float NC_WIND_BASE_SPEED = 12.0;

vec2 ncWindOffsetXZ(float timeSec)
{
    float driftMul = clamp(cam.cloudShape2Params.w, 0.0, 3.0);
    return windDirXZ() * (NC_WIND_BASE_SPEED * driftMul * windStrength() * timeSec);
}

struct NcCloudParams
{
    float bottomHeight;
    float thickness;
    float topHeight;
    float rain;
    float thunder;
    float weatherCoupling;
    float stormBuild;
    float coverage;
    float sigmaT;
    // 2026-12-10 每朵云密度随机：sigmaUnit = 每单位云密度的 sigmaT
    //（= sigmaT / 全局密度），随机开关打开时用它把滑条值换算成 sigmaT。
    float sigmaUnit;
    float densityRand;
    float densityRandMin;
    float noiseScale;
    float cloudType;
    float erosionStrength;
    float baseErosion;
    float msStrength;
    float silverSpread;
    float silverStrength;
    float backlitSilverLining;
    float stormDarkness;
    float lightningStrength;
    float sunsetWarmth;
    float viewDistance;
    float clusterBreakup;
    float onlineResidual;
    float weatherScale;
    float profileCurve;
    float wispyStrength;
    float powderEffect;
    float virgaStrength;
    float alpenglowContrast;
    float driftSpeedMul;
    float convectionSpeed;
    int morphMode;
    float anvilStrength;
    float waveDeckStrength;
    float sh1Strength;
    float mieOpticsStrength;
    float crepuscularStrength;
    float orographicStrength;
    float turbulenceBoil;
    float detailScale;
    float detailContrast;
    float sharpness;
    float bottomSmoothHeight;
    float windShearMul;
    float cloudCurvatureRadius;
    float l2Coverage;
    float l2Density;
    float l2StartH;
    float l2Scale;
    vec2 anchorXZ;
    float timeSec;
    int viewSteps;
#ifdef NC_MARCH_DENSITY_PRECOMPUTE
    // Local to the view shader. Populated after the empty-ray exit.
    vec2 densityWindDir;
    vec2 densityWindOffset;
    float densityViewDistance;
#endif
};

// 2026-12-10 每朵云密度随机：约 4.2 km 云团尺度的平滑双线性哈希。
// 只依赖世界 XZ（已含风偏移），云团移动时浓淡一起移动，不会逐帧闪。
float ncCloudDensityHash(vec2 p)
{
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

float ncCloudDensityRand01(vec2 pXZ)
{
    const float cell = 4200.0;
    vec2 g = pXZ / cell;
    vec2 i = floor(g);
    vec2 f = fract(g);
    f = f * f * (3.0 - 2.0 * f);
    float a = ncCloudDensityHash(i);
    float b = ncCloudDensityHash(i + vec2(1.0, 0.0));
    float c = ncCloudDensityHash(i + vec2(0.0, 1.0));
    float d = ncCloudDensityHash(i + vec2(1.0, 1.0));
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}

// 解析当前采样点的 sigmaT：开关关 = 原 p.sigmaT（逐位旧路径）；
// 开关开 = 云团随机密度（滑条值）→ sigmaT，范围 [densityRandMin, 5.0]。
float ncResolveSigmaT(NcCloudParams p, vec2 pXZ)
{
    if(p.densityRand < 0.5)
    {
        return p.sigmaT;
    }
    float densityValue = mix(p.densityRandMin, 5.0, ncCloudDensityRand01(pXZ));
    return p.sigmaUnit * densityValue;
}

NcCloudParams ncLoadCloudParams()
{
    NcCloudParams p;
    p.bottomHeight = max(cam.cloudParams0.x, 96.0);
    p.thickness = max(cam.cloudParams0.y, 256.0);
    p.topHeight = p.bottomHeight + p.thickness;
    p.rain = clamp(cam.weatherParams.x, 0.0, 1.0);
    p.thunder = clamp(cam.weatherParams.y, 0.0, 1.0);
    p.weatherCoupling = clamp(cam.cloudSkyHueParams.w, 0.0, 2.0);
    p.stormBuild = clamp((p.rain * 0.85 + p.thunder * 0.70) * p.weatherCoupling, 0.0, 1.35);
    p.coverage = clamp(mix(cam.cloudParams0.z, 0.94, clamp(p.stormBuild * 0.85, 0.0, 1.0)), 0.05, 0.96);
    p.sigmaT = 0.026 * (clamp(cam.cloudParams0.w, 0.10, 15.0) / 1.80) * (1.0 + p.stormBuild * 0.35);
    p.sigmaUnit = p.sigmaT / max(clamp(cam.cloudParams0.w, 0.10, 15.0), 0.10);
    p.densityRand = cam.cloudDensityRandParams.x > 0.5 ? 1.0 : 0.0;
    p.densityRandMin = clamp(cam.cloudDensityRandParams.y, 0.10, 5.0);
    p.noiseScale = clamp(cam.cloudParams3.z / 0.55, 0.22, 2.5);
    p.cloudType = clamp(cam.cloudParams5.x + p.stormBuild * 0.30, 0.0, 1.0);
    p.erosionStrength = clamp(cam.cloudParams5.y, 0.0, 2.0);
    p.baseErosion = clamp(cam.cloudLightParams2.w, 0.0, 1.5);
    p.msStrength = clamp(cam.cloudParams6.x > 0.001 ? cam.cloudParams6.x : 0.85, 0.0, 1.5);
    p.silverSpread = clamp(cam.cloudLightParams2.y, 0.0, 2.0);
    p.silverStrength = clamp(cam.cloudParams2.z, 0.0, 1.0);
    p.backlitSilverLining = clamp(cam.cloudParams9.w, 0.0, 2.0);
    p.stormDarkness = clamp(cam.cloudSkyHueParams.x, 0.0, 2.0);
    p.lightningStrength = clamp(cam.cloudSkyHueParams.y, 0.0, 3.0);
    p.sunsetWarmth = clamp(cam.cloudSkyHueParams.z, 0.0, 2.0);
    p.viewDistance = clamp(cam.cloudParams1.z, 4000.0, 60000.0);
    p.clusterBreakup = clamp(cam.cloudTemporalParams.w, 0.0, 1.5);
    p.onlineResidual = clamp(cam.cloudAerialParams.w, 0.0, 1.0);
    p.weatherScale = mix(0.65, 1.85, clamp(cam.cloudParams1.y, 0.0, 1.0));
    p.profileCurve = clamp(cam.cloudShape2Params.z > 0.05 ? cam.cloudShape2Params.z : 1.15, 0.35, 2.5);
    p.wispyStrength = clamp(cam.cloudDetailParams.x, 0.0, 2.0);
    p.powderEffect = clamp(cam.cloudLightParams2.x, 0.0, 2.0);
    p.virgaStrength = clamp(cam.cloudMoonParams.z, 0.0, 2.0);
    p.alpenglowContrast = clamp(cam.cloudMoonParams.w, 0.0, 2.0);
    p.driftSpeedMul = clamp(cam.cloudShape2Params.w, 0.0, 3.0);
    p.convectionSpeed = clamp(cam.cloudDetailParams.y, 0.0, 3.0);
    p.morphMode = clamp(int(floor(cam.cloudAmbientParams.x + 0.5)), 0, 5);
    p.anvilStrength = clamp(cam.cloudAmbientParams.y, 0.0, 2.0);
    p.waveDeckStrength = clamp(cam.cloudAmbientParams.z, 0.0, 2.0);
    p.sh1Strength = clamp(cam.cloudAmbientParams.w, 0.0, 2.0);
    p.mieOpticsStrength = clamp(cam.cloudMsParams2.x, 0.0, 2.0);
    p.crepuscularStrength = clamp(cam.cloudMsParams2.y, 0.0, 2.0);
    p.orographicStrength = clamp(cam.cloudMsParams2.z, 0.0, 2.0);
    p.turbulenceBoil = clamp(cam.cloudMsParams2.w, 0.0, 2.0);
    p.detailScale = clamp(cam.cloudShape2Params.x > 0.05 ? cam.cloudShape2Params.x : 1.0, 0.40, 2.50);
    p.detailContrast = clamp(cam.cloudShape2Params.y > 0.05 ? cam.cloudShape2Params.y : 1.0, 0.25, 2.00);
    p.sharpness = clamp(cam.cloudLightParams2.z > 0.01 ? cam.cloudLightParams2.z : 0.75, 0.10, 2.00);
    p.bottomSmoothHeight = clamp(cam.cloudShapeParams.x >= 0.0 ? cam.cloudShapeParams.x : 0.22, 0.02, 0.45);
    p.windShearMul = clamp(cam.cloudShapeParams.y >= 0.0 ? cam.cloudShapeParams.y : 1.0, 0.0, 3.0);
    float curvMul = clamp(cam.cloudShapeParams.w >= 0.5 ? cam.cloudShapeParams.w : 4.5, 1.0, 12.0);
    p.cloudCurvatureRadius = NC_PLANET_RADIUS / curvMul;
    p.l2Coverage = clamp(cam.cloudPhiParams.x, 0.0, 1.5);
    p.l2Density = clamp(cam.cloudPhiParams.y > 0.01 ? cam.cloudPhiParams.y : 0.85, 0.10, 2.0);
    p.l2StartH = clamp(cam.cloudPhiParams.z >= 0.45 ? cam.cloudPhiParams.z : 0.72, 0.55, 0.85);
    p.l2Scale = clamp(cam.cloudPhiParams.w > 0.05 ? cam.cloudPhiParams.w : 1.0, 0.40, 2.50);
    p.anchorXZ = cam.cloudParams3.xy;
    p.timeSec = max(uintBitsToFloat(cam.padding), 0.0);
    p.viewSteps = int(clamp(cam.cloudParams2.x, 32.0, 96.0));
    return p;
}

float ncRemap01(float v, float lo, float hi)
{
    return clamp((v - lo) / max(hi - lo, 1.0e-4), 0.0, 1.0);
}

// Exact mathematical positive modulo in [0, m-1] using unsigned OpUMod (zero GLSL signed '%' UB).
int ncPosMod(int a, int m)
{
    uint u = uint(a + m * 1048576);
    return int(u % uint(m));
}

// Numerically stable cancellation-free spherical shell intersection.
float ncIntersectShell(float originR, float rayDirY, float sphereR)
{
    float b = originR * rayDirY;
    float c0 = (originR - sphereR) * (originR + sphereR);
    float d = b * b - c0;
    if(d < 0.0)
    {
        return -1.0;
    }
    float s = sqrt(d);
    float q = -(b + (b >= 0.0 ? s : -s));
    if(abs(q) < 1.0e-9)
    {
        return 0.0;
    }
    return c0 / q;
}

// Exact two-root cancellation-free ray-sphere intersection: returns (tNear, tFar) with tNear <= tFar.
vec2 ncIntersectSphere2(vec3 rayOriginPlanet, vec3 rayDir, float sphereR)
{
    float originR = length(rayOriginPlanet);
    float b = dot(rayOriginPlanet, rayDir);
    float c0 = (originR - sphereR) * (originR + sphereR);
    float d = b * b - c0;
    if(d < 0.0)
    {
        return vec2(-1.0, -1.0);
    }
    float s = sqrt(d);
    if(b >= 0.0)
    {
        float q = -b - s;
        float tFar = (abs(q) > 1.0e-9) ? (c0 / q) : 0.0;
        return vec2(q, tFar);
    }
    else
    {
        float q = -b + s;
        float tNear = (abs(q) > 1.0e-9) ? (c0 / q) : 0.0;
        return vec2(tNear, q);
    }
}

bool ncComputeCloudShellRange(
    vec3 rayOriginPlanet,
    vec3 rayDir,
    float bottomR,
    float topR,
    out float marchStart,
    out float marchEnd,
    out bool insideShell)
{
    marchStart = 0.0;
    marchEnd = 0.0;
    insideShell = false;
    float originR = length(rayOriginPlanet);
    vec2 botHit = ncIntersectSphere2(rayOriginPlanet, rayDir, bottomR);
    vec2 topHit = ncIntersectSphere2(rayOriginPlanet, rayDir, topR);
    if(originR < bottomR)
    {
        if(botHit.y <= 0.0 || topHit.y <= 0.0)
        {
            return false;
        }
        marchStart = max(botHit.y, 0.0);
        marchEnd = topHit.y;
        return marchEnd > marchStart;
    }
    else if(originR <= topR)
    {
        insideShell = true;
        marchStart = 0.0;
        marchEnd = (botHit.x > 0.0) ? min(botHit.x, topHit.y) : topHit.y;
        return marchEnd > 0.0;
    }
    else
    {
        if(topHit.y <= 0.0)
        {
            return false;
        }
        marchStart = max(topHit.x, 0.0);
        marchEnd = (botHit.x > 0.0) ? min(botHit.x, topHit.y) : topHit.y;
        return marchEnd > marchStart;
    }
}

float ncEffectiveViewDistance(NcCloudParams p)
{
    return clamp(max(p.viewDistance, max(p.bottomHeight, 1000.0) * 28.0), 8000.0, 120000.0);
}

// Cancellation-free camera-centered spherical altitude (eliminates float32 R_planet^2 precision jitter at far range)
float ncHeight01(vec3 posAlt, vec3 camAlt, NcCloudParams p)
{
    vec2 dXZ = posAlt.xz - camAlt.xz;
    float alt = posAlt.y + dot(dXZ, dXZ) / (2.0 * p.cloudCurvatureRadius + max(posAlt.y, -1000.0));
    return (alt - p.bottomHeight) / max(p.thickness, 1.0);
}

#include "cloud_dynamic_core.glsl"

float ncHeightProfile(float h, float ct, float profileCurve, float bottomSmoothHeight)
{
    // Crisp flat atmospheric condensation base (LCL shelf), never a floating round egg
    float botH = clamp(bottomSmoothHeight * 0.18, 0.025, 0.095);
    float bot = smoothstep(0.0, botH, h);
    float curveT = clamp((profileCurve - 0.4) / 1.8, 0.0, 1.0);
    float topH = clamp(mix(0.36, 0.88, ct) * mix(0.74, 1.04, curveT), 0.28, 0.92);
    float topSoft = mix(0.34, 0.54, curveT);
    float top = 1.0 - smoothstep(topH * topSoft, topH, h);
    return bot * top;
}

void ncSunBasis(vec3 lDir, out vec3 eL, out vec3 eU, out vec3 eS)
{
    vec2 hXZ = lDir.xz;
    float hl = length(hXZ);
    vec2 hs2 = (hl > 1.0e-4) ? (hXZ / hl) : vec2(1.0, 0.0);
    eL = lDir;
    eS = vec3(-hs2.y, 0.0, hs2.x);
    eU = normalize(cross(eS, eL));
}

// Seamless mesoscale sky partitioning across [0,1)^2 periodic weather tile:
// returns normalized regime weights (wCum, wCbAnvil, wStratWave, wAltoLenticular).
// Mode 0 = clean natural cumulus; Mode 5 = sunset framed cumulus + upper alto.
vec4 ncEvalSkyRegimeWeights(vec2 mapUv, int morphMode)
{
    if(morphMode == 0) return vec4(1.0, 0.0, 0.0, 0.0);
    if(morphMode == 1) return vec4(0.0, 1.0, 0.0, 0.0);
    if(morphMode == 2) return vec4(0.0, 0.0, 1.0, 0.0);
    if(morphMode == 3) return vec4(0.0, 0.0, 0.0, 1.0);
    if(morphMode == 5) return vec4(0.75, 0.0, 0.10, 0.15);

    vec2 a = mapUv * 6.2831853;
    vec2 w = a + vec2(
        sin(a.y * 2.0 + 0.7) * 0.65 + cos(a.x * 2.0 - a.y * 2.0) * 0.35,
        cos(a.x * 2.0 - 1.1) * 0.65 + sin(a.x * 2.0 + a.y * 2.0) * 0.35);
    float rx = sin(w.x * 2.0 + 0.4) * 0.62 + cos(w.x * 2.0 - w.y * 2.0 + 1.3) * 0.38;
    float ry = cos(w.y * 2.0 - 0.5) * 0.62 + sin(w.x * 2.0 + w.y * 2.0 - 0.8) * 0.38;
    float sCum  = smoothstep(-0.15, 0.45, -rx) * smoothstep(-0.15, 0.45, -ry);
    float sCb   = smoothstep(-0.05, 0.50,  rx) * smoothstep(-0.05, 0.50,  ry);
    float sWave = smoothstep(-0.10, 0.48, -rx) * smoothstep(-0.10, 0.48,  ry);
    float sAlto = smoothstep(-0.10, 0.48,  rx) * smoothstep(-0.10, 0.48, -ry);
    vec4 w4 = vec4(sCum, sCb, sWave, sAlto) + vec4(0.06, 0.0, 0.0, 0.0);
    return w4 / max(w4.x + w4.y + w4.z + w4.w, 1.0e-4);
}

// Advisor P0-2 + v10 multi-morphology photorealistic cloud density (zero-domain-gap parity with train_v10.cpp)
float ncSampleDensity(
    vec3 posAlt,
    vec3 camAlt,
    float detailMip,
    bool simpleMode,
    NcCloudParams p,
    sampler2D cloudMapTex,
    sampler3D baseTex,
    sampler3D detailTex,
    out float outH01
#ifdef NC_MARCH_WEATHER_REUSE
    , out float weatherSkip
#endif
    )
{
    if(dynamicCloudModeActive())
    {
#ifdef NC_MARCH_WEATHER_REUSE
        return dynamicSampleDensity(posAlt, camAlt, detailMip, simpleMode, p, cloudMapTex, baseTex, detailTex, outH01, weatherSkip);
#else
        return dynamicSampleDensity(posAlt, camAlt, detailMip, simpleMode, p, cloudMapTex, baseTex, detailTex, outH01);
#endif
    }
#ifdef NC_MARCH_WEATHER_REUSE
    weatherSkip = 0.0;
#endif
    outH01 = ncHeight01(posAlt, camAlt, p);
    if(outH01 <= 0.0 || outH01 >= 1.0)
    {
        return 0.0;
    }

#ifdef NC_MARCH_DENSITY_PRECOMPUTE
    vec2 windDir = p.densityWindDir;
    vec2 windUV = p.densityWindOffset;
#else
    vec2 windDir = windDirXZ();
    vec2 windUV = ncWindOffsetXZ(p.timeSec);
#endif
    vec2 pXZ = posAlt.xz - windUV - windDir * (outH01 * (260.0 * p.windShearMul));

    vec2 mapUv = pXZ / (NC_WEATHER_TILE * p.weatherScale) + 0.5;
    vec4 cmap = textureLod(cloudMapTex, mapUv, 0.0);
#ifdef NC_MARCH_WEATHER_REUSE
    weatherSkip = cmap.a;
#endif
    float cov = clamp(cmap.r, 0.0, 1.0);
    if(cov <= 0.05)
    {
        return 0.0;
    }

    float distToCam = length(posAlt - camAlt);
    float distFrac = clamp(distToCam / max(p.viewDistance, 4000.0), 0.0, 1.0);
    float farCovTrim = smoothstep(0.50, 0.96, distFrac) * 0.16;
    float effCov = clamp(cov - farCovTrim, 0.0, 1.0);
    if(p.morphMode == 5)
    {
        effCov *= 0.72;
    }
    if(effCov <= 0.04)
    {
        return 0.0;
    }

    float topMod = max(cmap.b, 0.35);
    float domeRadial = mix(0.54, 1.05, pow(smoothstep(0.06, 0.82, effCov), 0.72));
    float effTopMod = clamp(topMod * domeRadial, 0.30, 1.18);
    float ct = cmap.g;
    float hMeters = outH01 * p.thickness;
    vec4 reg = ncEvalSkyRegimeWeights(mapUv, p.morphMode);
    float anvilGate0 = smoothstep(0.48, 0.85, ct);

    // Anvil downwind flare (Mode 0 classic: thick-cloud tops only; Mode 1/4: Cumulonimbus regime reg.y)
    float anvilW = (p.morphMode == 0)
        ? (min(p.anvilStrength, 2.0) * anvilGate0)
        : (min(p.anvilStrength, 2.0) * reg.y * mix(smoothstep(0.38, 0.80, ct), 1.0, reg.y));
    vec2 bXZ = pXZ - windDir * (smoothstep(0.62, 0.96, outH01) * 420.0 * min(anvilW, 1.2));

    float vertScale = clamp(2400.0 / max(p.thickness, 600.0), 0.62, 1.25);
    vec2 shearXZ = bXZ - windDir * (smoothstep(0.25, 0.95, outH01) * 180.0 * p.windShearMul);
    vec3 bUvw = vec3(shearXZ.x, hMeters * vertScale, shearXZ.y) / (NC_BASE_TILE / p.noiseScale);
    vec4 b = textureLod(baseTex, bUvw, simpleMode ? 0.8 : clamp(detailMip * 0.30, 0.0, 1.0));

    // Subtle base undulation (preserves flat LCL shelf) + Mammatus underside domes under storm/anvil bellies
    float baseUndulate = (1.0 - b.g) * (0.08 * p.baseErosion) * (1.0 - smoothstep(0.0, 0.26, outH01));
    if(anvilW > 0.25 && cov > 0.42 && outH01 < 0.28)
    {
        float mam = (0.55 - pow(clamp(b.b, 0.0, 1.0), 1.35)) * 0.16 * min(anvilW, 1.5)
                  * smoothstep(0.42, 0.80, cov) * (1.0 - smoothstep(0.04, 0.28, outH01));
        baseUndulate += mam;
    }

    float effH01 = clamp((outH01 - baseUndulate) / effTopMod, 0.0, 1.0);
    float hg = ncHeightProfile(effH01, ct, p.profileCurve, p.bottomSmoothHeight);

    // Stratocumulus Undulatus parallel gravity-wave rolls (Mode 2/4: reg.z; Mode 0: subtle 0.25)
    float waveW = (p.morphMode == 0)
        ? (min(p.waveDeckStrength, 2.0) * 0.25 * (1.0 - anvilGate0))
        : (min(p.waveDeckStrength, 2.0) * reg.z);
    float crossCoord = dot(bXZ, vec2(-windDir.y, windDir.x));
    if(waveW > 0.05 && outH01 < 0.62)
    {
        float rollWave = 0.5 + 0.5 * sin(crossCoord * (6.2831853 / (1450.0 * p.weatherScale)) + (b.r - 0.5) * 1.8);
        float rollEnv = smoothstep(0.04, 0.16, outH01) * (1.0 - smoothstep(0.42, 0.62, outH01));
        hg = mix(hg, hg * mix(0.28, 1.28, rollWave), clamp(waveW * 0.72, 0.0, 0.85) * rollEnv);
    }

    // Altocumulus / Lenticular upper deck (Mode 3/4: reg.w; Mode 0: airy wind-stretched high veil)
    float altoW = (p.morphMode == 0)
        ? (min(p.waveDeckStrength, 2.0) * 0.25)
        : (min(p.waveDeckStrength, 2.0) * reg.w);
    float altoShape = 0.0;
    if(p.morphMode == 0)
    {
        if(altoW > 0.05 && outH01 > 0.64 && outH01 < 0.94)
        {
            float hVeil = ncRemap01(outH01, 0.64, 0.94);
            float veilEnv = pow(max(sin(clamp(hVeil, 0.0, 1.0) * NC_PI), 0.0), 1.60);
            float streak = ncRemap01(mix(b.a, b.r, 0.32), 0.38, 0.86);
            float fringeBand = smoothstep(0.10, 0.45, effCov) * (1.0 - smoothstep(0.58, 0.90, effCov) * 0.65);
            altoShape = streak * veilEnv * fringeBand * 0.34 * min(p.waveDeckStrength, 1.5);
        }
    }
    else if(altoW > 0.05 && outH01 > 0.56 && outH01 < 0.94)
    {
        float hAlto = ncRemap01(outH01, 0.58, 0.92);
        float lensEnv = pow(max(sin(clamp(hAlto, 0.0, 1.0) * NC_PI), 0.0), 1.45);
        float rib = 0.5 + 0.5 * sin((crossCoord / (950.0 * p.weatherScale) + b.r * 0.85) * 6.2831853);
        float lensCore = ncRemap01(mix(b.r, b.a, 0.55), 0.28, 0.84);
        altoShape = lensCore * lensEnv * mix(0.45, 1.15, rib) * smoothstep(0.18, 0.65, cov) * min(altoW, 1.25);
    }

    float midCrown = smoothstep(0.14, 0.48, outH01);
    float upperWisp = smoothstep(0.62, 0.95, outH01);
    float baseSpread = mix(1.14, 0.94, smoothstep(0.04, 0.52, outH01));
    float covAtH = clamp(effCov * baseSpread, 0.0, 0.98);
    float billowGain = clamp(p.detailContrast, 0.25, 2.0);
    float shaped = 0.0;
    if(hg > 0.002)
    {
        float anvilHeight = smoothstep(0.64, 0.94, outH01) * smoothstep(0.42, 0.88, ct);
        // .r = fluid curl body, .g = chiseled ridged terraces, .b = sharp crags, .a = windswept wisps
        float shelfNoise = mix(b.r, b.a, 0.32);
        float terraceBody = mix(b.r, b.g * 0.56 + b.b * 0.44, 0.68);
        float crownNoise = mix(terraceBody, mix(b.b, b.a, 0.42), upperWisp * 0.70);
        float shapeNoise = mix(shelfNoise, crownNoise, midCrown);
        shapeNoise = mix(shapeNoise, b.a, 0.26 * anvilHeight);

        float ridgeCarve = mix(b.g, b.b, midCrown * 0.65);
        float carveAmt = mix(0.24, 0.48, clamp((billowGain - 0.25) / 1.75, 0.0, 1.0));
        float baseShape = ncRemap01(shapeNoise, (1.0 - ridgeCarve) * carveAmt, 0.94) * hg;
        if(anvilW > 0.1 && outH01 > 0.66)
        {
            float anvilShelf = smoothstep(0.68, 0.82, outH01) * (1.0 - smoothstep(0.88, 0.99, outH01))
                             * min(anvilW, 1.35) * smoothstep(0.36, 0.72, effCov);
            baseShape = max(baseShape, anvilShelf * ncRemap01(b.a, 0.30, 0.84) * 0.78);
        }
        shaped = ncRemap01(baseShape, 1.0 - covAtH * 0.90, 1.0);
    }

    if(reg.w > 0.35)
    {
        float lowDeckScale = (p.morphMode == 3)
            ? 0.28
            : mix(1.0, 0.72, smoothstep(0.45, 0.90, reg.w));
        shaped = max(shaped * lowDeckScale, altoShape);
    }
    else if(altoShape > 0.01)
    {
        shaped = max(shaped, altoShape * 0.88);
    }
    if(shaped <= 0.005)
    {
        return 0.0;
    }

    float density = shaped;
    if(!simpleMode && p.erosionStrength > 0.01)
    {
        float convectY = p.timeSec * (2.5 * p.convectionSpeed);
        vec3 dPos = vec3(bXZ.x, hMeters - convectY, bXZ.y);
        float dTile = NC_DETAIL_TILE / (p.noiseScale * p.detailScale);
        float dMip = clamp(detailMip * 0.65, 0.0, 2.2);
        vec4 dn = textureLod(detailTex, dPos / dTile, dMip);
        float hf = dn.r;
        if(detailMip < 2.25 && shaped < 0.76)
        {
            float boilMul = 0.65 + 0.35 * clamp(p.turbulenceBoil, 0.0, 2.0);
            float curlAmp = (80.0 + 125.0 * p.wispyStrength) * mix(0.85, 1.35, smoothstep(0.45, 0.95, outH01)) * boilMul;
            vec3 curl = (dn.gba - 0.5) * curlAmp;
            hf = textureLod(detailTex, (dPos + curl) / dTile, dMip).r;
        }
        float hfPow = mix(1.0, 0.64, clamp((billowGain - 0.25) / 1.75, 0.0, 1.0));
        float hfRounded = mix(hf, pow(max(hf, 1.0e-4), hfPow), midCrown * 0.60);
        float erodeMask = smoothstep(0.02, 0.16, outH01) * (1.0 - shaped * mix(0.64, 0.44, clamp(p.wispyStrength * 0.5, 0.0, 1.0)));
        if(outH01 > 0.56 && (p.morphMode == 3 || (p.morphMode == 4 && reg.w > 0.25)))
        {
            erodeMask *= mix(1.0, 0.35, smoothstep(0.25, 0.75, reg.w));
        }
        density = ncRemap01(shaped, (1.0 - hfRounded) * ((0.30 + 0.14 * p.wispyStrength) * p.erosionStrength * erodeMask), 1.0);
    }

    // Gentle halo trim + non-inflating S-curve edge sharpness (0.75 = baseline)
    float sharpRatio = p.sharpness / 0.75;
    float trim = clamp(0.015 * sharpRatio, 0.002, 0.08);
    density = clamp((density - trim) / max(1.0 - trim, 0.25), 0.0, 1.0);
    if(p.sharpness >= 0.75)
    {
        float sAmt = clamp((p.sharpness - 0.75) / 1.25, 0.0, 1.0);
        float tight = smoothstep(0.03 + 0.06 * sAmt, 0.88 - 0.16 * sAmt, density);
        density = mix(density, tight, sAmt * 0.75);
    }
    else
    {
        float softPow = mix(1.45, 1.0, clamp((p.sharpness - 0.10) / 0.65, 0.0, 1.0));
        density = pow(max(density, 0.0), softPow);
    }
    if(density <= 0.001)
    {
        return 0.0;
    }

    float ramp = mix(0.85, 1.45, smoothstep(0.0, 0.28, outH01));
    float df = 1.0 - smoothstep(0.52, 0.98, distFrac);
    float distFade = df * mix(0.60, 1.0, df);
    float sigmaT = ncResolveSigmaT(p, pXZ);
    float finalDensity = density * ramp * distFade * sigmaT;
    if(p.virgaStrength > 0.01 && (p.rain > 0.15 || p.thunder > 0.15) && outH01 < 0.24 && cov > 0.42)
    {
        float virgaMask = smoothstep(0.24, 0.02, outH01) * smoothstep(0.42, 0.78, cov) * clamp(max(p.rain, p.thunder), 0.0, 1.0);
        finalDensity += virgaMask * p.virgaStrength * 0.22 * smoothstep(0.30, 0.80, b.a) * distFade * sigmaT;
    }
    return finalDensity;
}

#ifdef NC_MARCH_WEATHER_REUSE
// Shadow probes need only density. Keep their call sites and outputs unchanged.
float ncSampleDensity(vec3 posAlt, vec3 camAlt, float detailMip, bool simpleMode,
    NcCloudParams p, sampler2D cloudMapTex, sampler3D baseTex, sampler3D detailTex,
    out float outH01)
{
    float unusedSkip;
    return ncSampleDensity(posAlt, camAlt, detailMip, simpleMode, p,
        cloudMapTex, baseTex, detailTex, outH01, unusedSkip);
}
#endif

// ---- World-Space 2-Cascade Toroidal Clipmap (96 x 48 x 96: Cascade 0 [0..23] @ 160m, Cascade 1 [24..47] @ 640m) ----
void ncSampleWorldClipmap(
    vec3 posAlt,
    float h01,
    vec3 camAlt,
    sampler3D clip0Tex,
    sampler3D clip1Tex,
    out vec4 outL0,
    out vec4 outL1)
{
    vec2 snap0 = (floor(camAlt.xz / NC_CLIP_V0) + 0.5) * NC_CLIP_V0;
#ifdef NC_MARCH_LAZY_CLIP
    // Each cascade has one fetch pair. Only the overlap needs both pairs.
    float halfSpan0 = float(NC_CLIP_XZ) * 0.5 * NC_CLIP_V0;
    float edge0 = max(abs(posAlt.x - snap0.x), abs(posAlt.z - snap0.y)) / halfSpan0;
    float hClamped = clamp(h01, 0.0, 1.0);
    if(edge0 < 0.96)
    {
        vec2 uw0 = fract(posAlt.xz / (float(NC_CLIP_XZ) * NC_CLIP_V0));
        float v0 = (0.5 + hClamped * float(NC_CLIP_Y - 1)) / float(NC_CLIP_Y * 2);
        vec3 uvw0 = vec3(uw0.x, v0, uw0.y);
        outL0 = textureLod(clip0Tex, uvw0, 0.0);
        outL1 = textureLod(clip1Tex, uvw0, 0.0);
        if(edge0 < 0.80) return;
    }

    vec2 snap1 = (floor(camAlt.xz / NC_CLIP_V1) + 0.5) * NC_CLIP_V1;
    float halfSpan1 = float(NC_CLIP_XZ) * 0.5 * NC_CLIP_V1;
    vec2 rel1 = posAlt.xz - snap1;
    float r1 = length(rel1);
    float maxR1 = halfSpan1 * 0.90;
    vec2 clampedXZ1 = (r1 > maxR1) ? (snap1 + rel1 * (maxR1 / max(r1, 1.0))) : posAlt.xz;
    vec2 uw1 = fract(clampedXZ1 / (float(NC_CLIP_XZ) * NC_CLIP_V1));
    float v1 = (float(NC_CLIP_Y) + 0.5 + hClamped * float(NC_CLIP_Y - 1)) / float(NC_CLIP_Y * 2);
    vec3 uvw1 = vec3(uw1.x, v1, uw1.y);
    vec4 far0 = textureLod(clip0Tex, uvw1, 0.0);
    vec4 far1 = textureLod(clip1Tex, uvw1, 0.0);
    if(edge0 < 0.96)
    {
        float blend = smoothstep(0.80, 0.96, edge0);
        outL0 = mix(outL0, far0, blend);
        outL1 = mix(outL1, far1, blend);
    }
    else
    {
        outL0 = far0;
        outL1 = far1;
    }
#else
    vec2 snap1 = (floor(camAlt.xz / NC_CLIP_V1) + 0.5) * NC_CLIP_V1;
    float halfSpan0 = float(NC_CLIP_XZ) * 0.5 * NC_CLIP_V0;
    float halfSpan1 = float(NC_CLIP_XZ) * 0.5 * NC_CLIP_V1;
    float edge0 = max(abs(posAlt.x - snap0.x), abs(posAlt.z - snap0.y)) / halfSpan0;

    vec2 rel1 = posAlt.xz - snap1;
    float r1 = length(rel1);
    float maxR1 = halfSpan1 * 0.90;
    vec2 clampedXZ1 = (r1 > maxR1) ? (snap1 + rel1 * (maxR1 / max(r1, 1.0))) : posAlt.xz;

    float hClamped = clamp(h01, 0.0, 1.0);
    vec2 uw0 = fract(posAlt.xz / (float(NC_CLIP_XZ) * NC_CLIP_V0));
    vec2 uw1 = fract(clampedXZ1 / (float(NC_CLIP_XZ) * NC_CLIP_V1));
    float v0 = (0.5 + hClamped * float(NC_CLIP_Y - 1)) / float(NC_CLIP_Y * 2);
    float v1 = (float(NC_CLIP_Y) + 0.5 + hClamped * float(NC_CLIP_Y - 1)) / float(NC_CLIP_Y * 2);

    vec3 uvw0 = vec3(uw0.x, v0, uw0.y);
    vec3 uvw1 = vec3(uw1.x, v1, uw1.y);

    if(edge0 < 0.80)
    {
        outL0 = textureLod(clip0Tex, uvw0, 0.0);
        outL1 = textureLod(clip1Tex, uvw0, 0.0);
    }
    else if(edge0 < 0.96)
    {
        float blend = smoothstep(0.80, 0.96, edge0);
        vec4 c0L0 = textureLod(clip0Tex, uvw0, 0.0);
        vec4 c0L1 = textureLod(clip1Tex, uvw0, 0.0);
        vec4 c1L0 = textureLod(clip0Tex, uvw1, 0.0);
        vec4 c1L1 = textureLod(clip1Tex, uvw1, 0.0);
        outL0 = mix(c0L0, c1L0, blend);
        outL1 = mix(c0L1, c1L1, blend);
    }
    else
    {
        outL0 = textureLod(clip0Tex, uvw1, 0.0);
        outL1 = textureLod(clip1Tex, uvw1, 0.0);
    }
#endif
}

float ncHG(float cosTheta, float g)
{
    float g2 = g * g;
    float denom = max(1.0 + g2 - 2.0 * g * cosTheta, 1.0e-4);
    return NC_INV_4PI * (1.0 - g2) / (denom * sqrt(denom));
}

float ncEvalDualHG(float mu, float gf, float gb, float wf)
{
    return wf * ncHG(mu, gf) + (1.0 - wf) * ncHG(mu, gb);
}

// Returns (p1 [k=1], p2 [k=2], p3p [k>=3], pSilver) in a single vec4 (zero arrays).
// Calibrated for parallel sunlight across 360 deg: balanced Mie forward + genuine backscatter lobe,
// plus omega=0.999 energy-restored high-order diffuse reflection on sunlit anti-solar faces.
vec4 ncComputeV5Phases(float cosTheta, float silverSpread, float phaseFloor)
{
    if(dynamicCloudModeActive())
    {
        float u1 = ncEvalDualHG(cosTheta, 0.75, 0.10, 0.60);
        float u2 = ncEvalDualHG(cosTheta, 0.45, -0.15, 0.55);
        float u3p = NC_INV_4PI * 1.25;
        float uSilver = ncHG(cosTheta, 0.85);
        return vec4(max(u1, phaseFloor), max(u2, phaseFloor), max(u3p, phaseFloor), uSilver);
    }
    float p1 = ncEvalDualHG(cosTheta, 0.72, -0.42, 0.62);
    float p2 = ncEvalDualHG(cosTheta, 0.48, -0.28, 0.50);
    float backBias = 1.0 + 0.30 * smoothstep(0.15, -0.85, cosTheta);
    float p3p = NC_INV_4PI * 1.32 * backBias;
    float silverG = clamp(mix(0.82, 0.91, clamp(silverSpread * 0.5, 0.0, 1.0)), 0.78, 0.92);
    float pSilver = ncHG(cosTheta, silverG);
    return vec4(max(p1, phaseFloor), max(p2, phaseFloor), max(p3p, phaseFloor), pSilver);
}

// v11 Physical Mie RGB Phase: forward aureole/corona, thin-cloud RGB iridescence, cloudbow (141 deg), and glory (175 deg)
void ncComputeV11MiePhases(
    float cosTheta,
    float silverSpread,
    float phaseFloor,
    float mieStrength,
    float localSunOd,
    out vec3 outP1Rgb,
    out float outP2,
    out float outP3p,
    out vec3 outSilverRgb)
{
    vec4 base = ncComputeV5Phases(cosTheta, silverSpread, phaseFloor);
    outP1Rgb = vec3(base.x);
    outP2 = base.y;
    outP3p = base.z;
    outSilverRgb = vec3(base.w);
    if(mieStrength <= 0.01)
    {
        return;
    }
    float theta = acos(clamp(cosTheta, -1.0, 1.0));
    float thinGate = exp(-localSunOd * 0.48) * mieStrength;

    // 1) Aureole / solar corona peak (0..8 deg) + thin-cloud RGB iridescence (8..28 deg)
    vec3 invLam = vec3(0.84, 1.00, 1.18);
    vec3 xDiff = vec3(sin(min(theta, 0.55)) * 28.0) * invLam;
    vec3 coronaRing = vec3(0.5) + 0.5 * cos(xDiff * 2.2);
    float iridEnv = smoothstep(0.05, 0.16, theta) * (1.0 - smoothstep(0.32, 0.52, theta));
    vec3 iridTint = mix(vec3(1.0), vec3(0.88) + 0.24 * coronaRing, clamp(iridEnv * thinGate * 0.30, 0.0, 0.35));
    float aureole = exp(-theta * theta * 180.0) * (0.055 * mieStrength);
    outP1Rgb = outP1Rgb * iridTint + vec3(aureole);
    outSilverRgb = outSilverRgb * iridTint;

    // 2) Primary cloudbow (~141 deg) & antisolar glory (~175 deg)
    vec3 bow = exp(-pow((vec3(theta) - vec3(2.42, 2.46, 2.50)) / 0.065, vec3(2.0))) * (0.032 * mieStrength);
    vec3 glory = exp(-pow((vec3(theta) - vec3(3.03, 3.06, 3.09)) / 0.042, vec3(2.0))) * (0.042 * mieStrength);
    outP1Rgb += (bow + glory) * mix(0.35, 1.0, clamp(thinGate, 0.0, 1.5));
}

// v15 Physical conditioning (matches train_v15.cpp 1:1, includes altitude ice-glaciation)
void ncComputePhysicalConditioning(float h01, NcCloudParams p, vec4 reg, out float outAlbedo, out float outIceFrac)
{
    float clearStormAtten = clamp(p.stormDarkness, 0.0, 2.0) * 0.14;
    float weatherStormAtten = clamp(p.stormBuild * (0.55 + 0.35 * p.stormDarkness), 0.0, 1.0) * 0.72;
    float stormAmt = clamp(clearStormAtten + weatherStormAtten, 0.0, 1.0);
    outAlbedo = clamp(mix(0.9985, 0.85, (1.0 - smoothstep(0.06, 0.76, h01)) * stormAmt), 0.84, 0.9985);
    float baseIce = smoothstep(0.54, 0.92, h01) * (0.30 + 0.65 * clamp(p.anvilStrength * 0.5 + reg.y * 0.6, 0.0, 1.0)) + reg.w * 0.45;
    float altKm = (p.bottomHeight + h01 * p.thickness) * 0.001;
    float altIce = smoothstep(5.8, 8.5, altKm) * 0.85;
    outIceFrac = clamp(max(baseIce, altIce), 0.0, 1.0);
}

#endif
