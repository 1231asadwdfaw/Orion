#ifndef CLOUD_CIRRUS_V5_GLSL
#define CLOUD_CIRRUS_V5_GLSL

// 2026-11-21 统一风场：宿主在 include 本文件前已声明 cam（camera_ubo.glsl）。
#include "wind_common.glsl"

// High-altitude icy cirrus & cirrocumulus shader for volumetric_cloud_composite.comp & cloud_refl_dome.comp.
// 2026-12-06 Refactored Skeleton:
// - Numerically stable factored difference-of-squares planetary shell intersection
// - Non-tiling analytic 2D quintic gradient + divergence-free streamfunction curl + cellular puff primitives
// - Independent synoptic weather mask + curved jet-stream meander (decoupled from low cumulus cloudAtlas)
// - Feathery cirrus fibratus/uncinus + gossamer fallstreak veils + organic cellular cirrocumulus cloudlets
// - Distance-aware foreshortening LOD + field-aligned directional self-shadowing + calibrated curved-Earth airmass
// - ZERO local arrays (`funcArr=0`), ZERO signed modulo (`OpSMod=0`).

const float CIRRUS_PI = 3.14159265359;

float cirrusHG(float cosTheta, float g)
{
    float g2 = g * g;
    float denom = max(1.0 + g2 - 2.0 * g * cosTheta, 1.0e-4);
    return (1.0 - g2) / (4.0 * CIRRUS_PI * denom * sqrt(denom));
}

float cirrusAsymHalo(float theta, float thetaPeak)
{
    float d = theta - thetaPeak;
    float sigma = (d < 0.0) ? 0.011 : 0.032;
    float z = d / sigma;
    return exp(-0.5 * z * z);
}

vec3 cirrusHaloAndSundogRGB(
    float cosTheta,
    float lightElev,
    vec3 direction,
    float cirrusAmount,
    float rain,
    float haloStrength,
    bool isSun)
{
    float theta = acos(clamp(cosTheta, -1.0, 1.0));
    float haloGate =
        smoothstep(0.18, 0.50, cirrusAmount) *
        (1.0 - smoothstep(0.68, 0.96, cirrusAmount)) *
        smoothstep(0.08, 0.22, direction.y) *
        smoothstep(isSun ? 0.06 : 0.04, isSun ? 0.20 : 0.18, lightElev) *
        (1.0 - rain) *
        clamp(haloStrength, 0.0, 2.0);

    vec3 haloRGB = vec3(
        cirrusAsymHalo(theta, 0.3760),
        cirrusAsymHalo(theta, 0.3812),
        cirrusAsymHalo(theta, 0.3892));

    if(isSun)
    {
        haloRGB *= mix(vec3(1.12, 0.88, 0.64), vec3(1.0), smoothstep(0.06, 0.24, lightElev));
    }
    else
    {
        // Cool-silver 22 deg lunar ice halo at night
        haloRGB = vec3(dot(haloRGB, vec3(0.30, 0.59, 0.11))) * vec3(0.86, 0.92, 1.06) * 0.55;
    }

    return haloRGB * (0.28 * haloGate);
}

// Pure integer PCG-style hash -> vec2 in [0, 1) (zero OpSMod, zero sin() precision artifacts).
vec2 cirrusHash2(ivec2 p)
{
    uvec2 q = uvec2(p);
    q = q * uvec2(1597334673u, 3812015801u);
    q = (q.x ^ q.y) * uvec2(1597334673u, 3812015801u);
    q ^= q >> 15u;
    return vec2(q & 0xFFFFFFu) * (1.0 / 16777216.0);
}

vec2 cirrusGradUnit(ivec2 p)
{
    float ang = cirrusHash2(p).x * 6.28318530718;
    return vec2(cos(ang), sin(ang));
}

// 2D quintic gradient noise returning vec3(value in [-1, 1], dVal/dx, dVal/dy).
vec3 cirrusGradNoise2D(vec2 p)
{
    vec2 fi = floor(p);
    ivec2 i = ivec2(fi);
    vec2 f = p - fi;

    vec2 f2 = f * f;
    vec2 f3 = f2 * f;
    vec2 u = f3 * (f * (f * 6.0 - 15.0) + 10.0);
    vec2 du = 30.0 * f2 * ((f - 2.0) * f + 1.0);

    vec2 g00 = cirrusGradUnit(i + ivec2(0, 0));
    vec2 g10 = cirrusGradUnit(i + ivec2(1, 0));
    vec2 g01 = cirrusGradUnit(i + ivec2(0, 1));
    vec2 g11 = cirrusGradUnit(i + ivec2(1, 1));

    float v00 = dot(g00, f - vec2(0.0, 0.0));
    float v10 = dot(g10, f - vec2(1.0, 0.0));
    float v01 = dot(g01, f - vec2(0.0, 1.0));
    float v11 = dot(g11, f - vec2(1.0, 1.0));

    float k0 = v00;
    float k1 = v10 - v00;
    float k2 = v01 - v00;
    float k3 = v00 - v10 - v01 + v11;

    float val = (k0 + k1 * u.x + k2 * u.y + k3 * u.x * u.y) * 1.41421356;
    vec2 grad = (g00 + (g10 - g00) * u.x + (g01 - g00) * u.y + (g00 - g10 - g01 + g11) * (u.x * u.y)
        + du * vec2(k1 + k3 * u.y, k2 + k3 * u.x)) * 1.41421356;

    return vec3(clamp(val, -1.0, 1.0), grad);
}

// Fast scalar 2D quintic gradient noise in [0, 1].
float cirrusNoise2DVal(vec2 p)
{
    vec2 fi = floor(p);
    ivec2 i = ivec2(fi);
    vec2 f = p - fi;
    vec2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);

    float v00 = dot(cirrusGradUnit(i + ivec2(0, 0)), f - vec2(0.0, 0.0));
    float v10 = dot(cirrusGradUnit(i + ivec2(1, 0)), f - vec2(1.0, 0.0));
    float v01 = dot(cirrusGradUnit(i + ivec2(0, 1)), f - vec2(0.0, 1.0));
    float v11 = dot(cirrusGradUnit(i + ivec2(1, 1)), f - vec2(1.0, 1.0));

    float v = mix(mix(v00, v10, u.x), mix(v01, v11, u.x), u.y) * 0.70710678 + 0.5;
    return clamp(v, 0.0, 1.0);
}

float cirrusSmin(float a, float b, float k)
{
    float h = clamp(0.5 + 0.5 * (b - a) / k, 0.0, 1.0);
    return mix(b, a, h) - k * h * (1.0 - h);
}

// 3x3 smooth-minimum Voronoi cloudlet primitive in [0, 1] for cirrocumulus tufts.
float cirrusCellularPuff2D(vec2 p)
{
    vec2 fi = floor(p);
    ivec2 i = ivec2(fi);
    vec2 f = p - fi;
    float md = 4.0;
    for(int dy = -1; dy <= 1; ++dy)
    {
        for(int dx = -1; dx <= 1; ++dx)
        {
            ivec2 g = ivec2(dx, dy);
            vec2 jitter = cirrusHash2(i + g) * 0.78 + 0.11;
            vec2 diff = vec2(g) + jitter - f;
            md = cirrusSmin(md, length(diff), 0.18);
        }
    }
    float t = clamp(md * 1.15, 0.0, 1.0);
    return 1.0 - t * t * (3.0 - 2.0 * t);
}

vec4 sampleCirrusV5(
    vec3 origin,
    vec3 direction,
    vec3 lightDir,
    float sunElevation,
    vec3 skyRayColor,
    vec3 skyZenithColor,
    vec3 directSunColor,
    vec3 skySunSideColor,
    vec3 skyAntiSunColor,
    vec3 afterglowSunColor,
    float cirrusAltKm,
    float pixelAngle,
    float sunsetWarmth,
    float maxSceneDist,
    bool sunIsDirectLight,
    float lightningFlash,
    out float outDistance)
{
    outDistance = 1.0e6;

    vec4 hc0 = cam.highCloudParams0;
    if(hc0.x < 0.5 || abs(cam.weatherParams.z - 1.0) >= 0.25)
    {
        return vec4(0.0, 0.0, 0.0, 1.0);
    }

    float heightOffset = max(hc0.y, 800.0);
    float scale = max(hc0.z, 0.05);
    float speed = hc0.w;

    vec4 hc1 = cam.highCloudParams1;
    float densityKnob = max(hc1.x, 0.0);
    float coverage = clamp(hc1.y, 0.0, 1.0);
    int octaves = clamp(int(hc1.z + 0.5), 1, 6);
    float fadeDistance = max(hc1.w, 5000.0);
    float brightness = max(cam.highCloudParams2.x, 0.0);
    if(densityKnob <= 0.0 || coverage <= 0.005 || brightness <= 0.0)
    {
        return vec4(0.0, 0.0, 0.0, 1.0);
    }

    // Numerically stable factored difference-of-squares planetary shell intersection.
    vec3 camAlt = vec3(origin.x - cam.cloudParams3.x, origin.y, origin.z - cam.cloudParams3.y);
    float cirrusAltY = max(cam.cloudParams0.x, 96.0) + max(cam.cloudParams0.y, 256.0) + heightOffset;
    float originR = TYNDALL_RADIUS + camAlt.y;
    float shellR = TYNDALL_RADIUS + cirrusAltY;
    float b = originR * direction.y;
    float c = (originR - shellR) * (originR + shellR);
    float h = b * b - c;
    if(h < 0.0)
    {
        return vec4(0.0, 0.0, 0.0, 1.0);
    }
    float s = sqrt(h);
    float t0 = -b - s;
    float t1 = -b + s;
    float t = (t0 > 0.0) ? t0 : t1;
    if(t <= 0.0 || t > maxSceneDist || t > 240000.0)
    {
        return vec4(0.0, 0.0, 0.0, 1.0);
    }

    vec3 hitPosAlt = camAlt + direction * t;
    vec3 localUp = normalize(hitPosAlt + vec3(0.0, TYNDALL_RADIUS, 0.0));

    // Horizon fade & rain attenuation (cirrus is subtle/obscured during heavy downpours)
    float rain = clamp(cam.weatherParams.x, 0.0, 1.0);
    float horizonAlpha = smoothstep(0.008, 0.085, abs(direction.y));
    float distFade = exp(-t / fadeDistance) * horizonAlpha * mix(1.0, 0.35, rain);
    if(distFade <= 0.003)
    {
        return vec4(0.0, 0.0, 0.0, 1.0);
    }

    // Jet-stream coordinates (in km/scale) advected WITH Layer 1 windDirXZ().
    float cTime = max(uintBitsToFloat(cam.padding), 0.0);
    vec2 windDir = windDirXZ();
    vec2 perpDir = vec2(-windDir.y, windDir.x);
    vec2 windAdvect = windDir * (speed * cTime * 18.0);
    vec2 worldXZ = hitPosAlt.xz - windAdvect;
    vec2 pKm = vec2(dot(worldXZ, windDir), dot(worldXZ, perpDir)) * (0.001 / scale);

    // Synoptic jet-stream meander (~38 km wavelength)
    vec3 psiLarge = cirrusGradNoise2D(pKm * vec2(0.022, 0.032) + vec2(3.7, 11.3));
    vec2 curlLarge = vec2(psiLarge.z, -psiLarge.y);
    vec2 pFlow = pKm + curlLarge * vec2(5.5, 9.5);

    // Independent synoptic macro weather mask (decoupled from low cumulus cloudAtlas)
    float frontBand = cirrusNoise2DVal(pFlow * vec2(0.026, 0.062) + vec2(17.1, 5.4));
    float frontPatch = cirrusNoise2DVal(pFlow * vec2(0.065, 0.095) + vec2(-9.2, 23.6));
    float macroField = clamp(frontBand * 0.62 + frontPatch * 0.38, 0.0, 1.0);
    float covLo = mix(0.76, 0.14, coverage);
    float covHi = covLo + mix(0.24, 0.36, coverage);
    float macroMask = smoothstep(covLo, covHi, macroField) * smoothstep(0.0, 0.04, coverage);
    if(macroMask <= 0.002)
    {
        return vec4(0.0, 0.0, 0.0, 1.0);
    }

    // Synoptic auto-morphology selector (0 = pure fibratus/uncinus, 1 = cirrocumulus mackerel)
    float morphMix = clamp(cam.highCloudParams2.z, 0.0, 1.0);
    float autoMackerel = 0.0;
    if(morphMix > 0.005 && morphMix < 0.95)
    {
        float autoMackerelField = cirrusNoise2DVal(pFlow * vec2(0.038, 0.048) + vec2(41.2, -19.8));
        autoMackerel = smoothstep(0.46, 0.74, autoMackerelField);
    }
    float mackerelMask = clamp(
        mix(autoMackerel * smoothstep(0.0, 0.40, morphMix), 1.0, smoothstep(0.45, 0.95, morphMix)),
        0.0, 1.0);

    // Distance-aware foreshortening LOD & mesoscale shear swirl (~7 km)
    float cosViewLocal = max(dot(direction, localUp), 0.14);
    float footKm = (t * max(pixelAngle, 1.0e-4) / cosViewLocal) * (0.001 / scale);
    float detailLod1 = 1.0 - smoothstep(0.08, 0.45, footKm);
    float detailLod2 = 1.0 - smoothstep(0.03, 0.18, footKm);

    vec3 psiMid = cirrusGradNoise2D(pFlow * vec2(0.11, 0.19) + vec2(-13.4, 7.8));
    vec2 curlMid = vec2(psiMid.z, -psiMid.y);
    vec2 pShear = pFlow + curlMid * vec2(1.4, 2.6);

    const mat2 rot14 = mat2(0.970, 0.242, -0.242, 0.970);
    const mat2 rotM11 = mat2(0.982, -0.191, 0.191, 0.982);

    // Component A: Feathery Cirrus Fibratus & Uncinus + Gossamer Fallstreak Veil
    float plume0 = cirrusNoise2DVal(pShear * vec2(0.16, 0.72) + vec2(4.2, -8.1));
    float streak1 = cirrusNoise2DVal(
        (rot14 * pShear) * vec2(0.32, 1.65) + vec2(0.75 * psiMid.x, 0.35 * psiMid.y) + vec2(19.3, 12.7));
    float hair2 = 0.5;
    if(octaves >= 3 && detailLod1 > 0.01)
    {
        float rawHair = cirrusNoise2DVal(
            (rotM11 * (pShear + curlMid * 0.45)) * vec2(0.68, 3.85) + vec2(-27.5, 31.1));
        hair2 = mix(0.5, rawHair, detailLod1);
    }
    float wisp3 = 0.5;
    if(octaves >= 4 && detailLod2 > 0.01)
    {
        float rawWisp = cirrusNoise2DVal(
            (rot14 * pShear) * vec2(1.45, 7.20) + curlMid * 0.9 + vec2(53.2, -41.7));
        wisp3 = mix(0.5, rawWisp, detailLod2);
    }

    float erodedMacro = smoothstep(0.0, 0.85,
        macroMask + (streak1 - 0.5) * 0.32 * smoothstep(0.0, 0.45, macroMask));

    float fibratusDensity = 0.0;
    if(mackerelMask < 0.99)
    {
        float fibratusBase = plume0 * 0.48 + streak1 * 0.30 + hair2 * 0.15 + wisp3 * 0.07;
        float coreStreak = smoothstep(0.44, 0.80, fibratusBase);
        float tuftRaw = cirrusNoise2DVal(pFlow * vec2(0.28, 0.42) + curlMid * 0.65 + vec2(-5.3, 14.9));
        float uncinusTuft = pow(smoothstep(0.54, 0.88, tuftRaw), 1.6) * smoothstep(0.36, 0.68, plume0) * 0.42;
        float gossamerVeil = smoothstep(0.24, 0.66, plume0 * 0.72 + streak1 * 0.28) * 0.26;
        fibratusDensity = clamp(coreStreak * (0.72 + 0.42 * hair2) + uncinusTuft + gossamerVeil, 0.0, 1.0) * erodedMacro;
    }

    // Component B: Organic Cirrocumulus Mackerel Cloudlets
    float mackerelDensity = 0.0;
    if(mackerelMask > 0.01)
    {
        vec2 pMac = pFlow + curlMid * 0.55;
        float cellMain = cirrusCellularPuff2D(pMac * vec2(0.75, 1.18) + vec2(8.1, -3.4));
        float cellFine = 0.55;
        if(detailLod1 > 0.01)
        {
            float rawCellFine = cirrusCellularPuff2D((rot14 * pMac) * vec2(1.65, 2.10) + vec2(-14.2, 19.7));
            cellFine = mix(0.55, rawCellFine, detailLod1);
        }
        float waveCrest = mix(0.72, 1.15, 0.5 + 0.5 * sin(pShear.x * 1.65 + psiMid.x * 2.4 + plume0 * 1.8));
        float cloudlets = smoothstep(0.28, 0.78, (cellMain * 0.68 + cellFine * 0.32) * waveCrest);
        float macSheet = smoothstep(0.32, 0.74, plume0) * 0.16;
        mackerelDensity = clamp((cloudlets * 0.86 + macSheet) * erodedMacro, 0.0, 1.0);
    }

    float cirrusAmount = clamp(mix(fibratusDensity, mackerelDensity, mackerelMask) * distFade, 0.0, 1.0);
    if(cirrusAmount <= 0.002)
    {
        return vec4(0.0, 0.0, 0.0, 1.0);
    }

    float airmass = clamp(1.0 / mix(1.0, cosViewLocal, 0.78), 1.0, 3.6);
    float opticalDepth = clamp(densityKnob, 0.0, 4.0) * 0.52 * cirrusAmount * airmass;
    float alpha = clamp(1.0 - exp(-opticalDepth), 0.0, 0.84);
    if(alpha <= 0.002)
    {
        return vec4(0.0, 0.0, 0.0, 1.0);
    }
    outDistance = t;

    // Curved-Earth high-altitude solar persistence & field-aligned directional self-shadowing
    float hitSunCos = dot(lightDir, localUp);
    float highSunVis = sunIsDirectLight
        ? smoothstep(-0.095, 0.025, hitSunCos)
        : smoothstep(-0.04, 0.06, hitSunCos);

    float sunShadow = 1.0;
    float rimBoost = 1.0;
    if(cirrusAmount > 0.03 && t < 90000.0 && (highSunVis > 0.02 || sunElevation > -0.14))
    {
        float sunStepKm = clamp(0.70 / max(abs(lightDir.y), 0.22), 0.70, 2.20) / scale;
        vec2 sunDeltaKm = vec2(dot(lightDir.xz, windDir), dot(lightDir.xz, perpDir)) * sunStepKm;
        vec2 pFlowSun = pFlow + sunDeltaKm;
        vec2 pShearSun = pShear + sunDeltaKm;

        float sBand = cirrusNoise2DVal(pFlowSun * vec2(0.026, 0.062) + vec2(17.1, 5.4));
        float sPatch = cirrusNoise2DVal(pFlowSun * vec2(0.065, 0.095) + vec2(-9.2, 23.6));
        float sMacro = smoothstep(covLo, covHi, clamp(sBand * 0.62 + sPatch * 0.38, 0.0, 1.0));
        float sPlume = cirrusNoise2DVal(pShearSun * vec2(0.16, 0.72) + vec2(4.2, -8.1));
        float sStreak = cirrusNoise2DVal(
            (rot14 * pShearSun) * vec2(0.32, 1.65) + vec2(0.75 * psiMid.x, 0.35 * psiMid.y) + vec2(19.3, 12.7));
        float sFib = smoothstep(0.36, 0.78, sPlume * 0.62 + sStreak * 0.38) * sMacro;
        float sunDensity = sFib;
        if(mackerelMask > 0.15)
        {
            float sCell = cirrusCellularPuff2D((pFlowSun + curlMid * 0.55) * vec2(0.75, 1.18) + vec2(8.1, -3.4));
            float sMac = smoothstep(0.28, 0.78, sCell) * sMacro;
            sunDensity = mix(sFib, sMac, mackerelMask);
        }
        sunShadow = exp(-sunDensity * (1.05 * clamp(densityKnob, 0.25, 3.0)));
        rimBoost = 1.0 + clamp((cirrusAmount - sunDensity) * 0.45, 0.0, 0.25);
    }

    float cosTheta = clamp(dot(direction, lightDir), -1.0, 1.0);
    float haloStrength = cam.highCloudParams2.y;
    float activeLightElev = sunIsDirectLight ? sunElevation : lightDir.y;
    vec3 haloAndSundogRGB = cirrusHaloAndSundogRGB(
        cosTheta, activeLightElev, direction, cirrusAmount, rain, haloStrength, sunIsDirectLight);
    float sunIncidence = smoothstep(-0.10, 0.22, hitSunCos);
    float selfTrans = exp(-cirrusAmount * 0.45);
    float eveningW = twilightEveningWeight();
    float sunSideCos = clamp(dot(direction, sunDirection()), -1.0, 1.0);

    vec4 nnIn0 = vec4(
        clamp(log2(1.0 + opticalDepth) / 2.2, 0.0, 1.0),
        cirrusAmount,
        mackerelMask,
        sunShadow);
    vec4 nnIn1 = vec4(
        cosTheta,
        clamp(direction.y, 0.008, 1.0),
        clamp(hitSunCos, -0.5, 1.0),
        clamp(sunElevation, -0.8, 1.0));
    vec4 nnIn2 = vec4(
        eveningW,
        rain,
        clamp(sunsetWarmth * 0.5, 0.0, 1.0),
        sunIsDirectLight ? 1.0 : 0.0);
    vec4 nnIn3 = vec4(
        sunSideCos,
        clamp((cirrusAltKm - 4.0) / 14.0, 0.0, 1.0),
        clamp(t / 120000.0, 0.0, 1.0),
        selfTrans);

    vec3 nnDirectTint;
    float nnMsForward;
    vec3 nnAmbientTint;
    float nnGroundBounce;
    evalCloudCirrusMLP8(nnIn0, nnIn1, nnIn2, nnIn3,
        nnDirectTint, nnMsForward, nnAmbientTint, nnGroundBounce);

    float rainAtten = mix(1.0, 0.35, rain);
    vec3 directLit = directSunColor * highSunVis * sunIncidence * nnDirectTint *
        (vec3(nnMsForward) + haloAndSundogRGB * 0.58) * sunShadow * selfTrans * rainAtten * rimBoost;

    // Civil twilight / Blue Hour curved-Earth solar afterglow over Earth's shadow
    if(!sunIsDirectLight && sunElevation > -0.14)
    {
        float afterglowVis = smoothstep(-0.11, -0.01, hitSunCos);
        directLit += afterglowSunColor * afterglowVis * nnDirectTint * nnMsForward *
            sunShadow * selfTrans * rainAtten * rimBoost;
    }

    // Fiery mackerel underside + curved-Earth shadow silhouette coupling
    float mackerelEarthVis = 1.0;
    if(mackerelMask > 0.15 && sunElevation < 0.16 && sunElevation > -0.095)
    {
        float rHitKm = length(hitPosAlt + vec3(0.0, TYNDALL_RADIUS, 0.0)) * 0.001;
        float altKmC = max(rHitKm - 6360.0, 1.0);
        float earthHorizC = -sqrt(max(2.0 * altKmC / 6360.0, 0.0)) - 0.010;
        float hitTrueSunCos = dot(sunDirection(), localUp);
        mackerelEarthVis = smoothstep(earthHorizC - 0.010, earthHorizC + 0.016, hitTrueSunCos);
        float limbC = 1.0 - smoothstep(earthHorizC - 0.005, earthHorizC + 0.085, hitTrueSunCos);
        vec3 fGold = mix(vec3(1.42, 0.96, 0.42), vec3(1.52, 0.84, 0.22), eveningW);
        vec3 fOrange = mix(vec3(1.62, 0.54, 0.20), vec3(1.78, 0.36, 0.07), eveningW);
        vec3 fCrimson = mix(vec3(1.42, 0.24, 0.26), vec3(1.52, 0.14, 0.12), eveningW);
        vec3 fSpec = mix(mix(fGold, fOrange, smoothstep(0.15, 0.58, limbC)), fCrimson, smoothstep(0.58, 0.96, limbC));
        float macFireW = smoothstep(0.15, 0.65, mackerelMask) * (1.0 - rain * 0.75);
        directLit *= mix(vec3(1.0), fSpec * mix(0.25, 1.75, mackerelEarthVis), macFireW * (1.0 - smoothstep(0.06, 0.16, sunElevation)));
    }

    float sunSideBias = pow(clamp(sunSideCos * 0.5 + 0.5, 0.0, 1.0), 1.4);
    vec3 skyHorizDir = mix(skyAntiSunColor, skySunSideColor, sunSideBias);
    vec3 ambientBase = mix(skyZenithColor, mix(skyRayColor, skyHorizDir, 0.55), 0.52);
    float macSilhouette = mix(1.0, mix(0.35, 1.0, mackerelEarthVis), smoothstep(0.15, 0.65, mackerelMask) * (1.0 - rain * 0.75));
    vec3 ambientLit = ambientBase * nnAmbientTint * (0.36 + 0.24 * selfTrans) * macSilhouette;

    vec3 groundLit = mix(skySunSideColor, max(directSunColor, afterglowSunColor) * 0.14, 0.45) *
        nnGroundBounce * (0.35 + 0.65 * selfTrans);

    vec3 lightningLit = vec3(0.55, 0.68, 1.00) * (lightningFlash * 0.18 * selfTrans);

    vec3 radiance = (directLit + ambientLit + groundLit + lightningLit) * brightness;

    // Exact Hillaire closed-form spectral RGB camera->cirrus atmospheric transmittance (T_path)
    float camAltKm = clamp(max(origin.y, 0.0) * 0.001, 0.02, 14.0);
    float hitAltKm = max(clamp(cirrusAltKm * 0.72, 5.5, 11.5), camAltKm + 0.5);
    vec3 tCamTop = skyHilTransmittanceToTop(skyTransmittanceLut, SKY_HIL_BOTTOM_KM + camAltKm, clamp(direction.y, 0.004, 1.0));
    vec3 tHitTop = max(skyHilTransmittanceToTop(skyTransmittanceLut, SKY_HIL_BOTTOM_KM + hitAltKm, clamp(dot(direction, localUp), 0.004, 1.0)), vec3(1.0e-4));
    vec3 tPath = clamp(tCamTop / tHitTop, vec3(0.0), vec3(1.0));
    tPath = pow(max(tPath, vec3(1.0e-4)), vec3(clamp(cam.cloudAerialParams.x, 0.45, 2.0)));
    tPath *= mix(0.25, 1.0, smoothstep(0.008, 0.095, direction.y));
    radiance = radiance * tPath + skyRayColor * (vec3(1.0) - tPath);

    // Premultiply alpha & preserve crisp atmospheric integration into distant sky
    vec3 finalRgb = radiance * alpha;
    float finalTrans = 1.0 - alpha;
    return vec4(finalRgb, finalTrans);
}

#endif
