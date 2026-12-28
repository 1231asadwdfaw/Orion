// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef FOG_FROXEL_COMMON_GLSL
#define FOG_FROXEL_COMMON_GLSL

// ===========================================================================
// Volumetric Fog & Volumetric Light — Shared Froxel Math & Utilities
//
// 3D Froxel grid:
//   XY : frustum-aligned screen grid (froxelW x froxelH)
//   Z  : N = 64 slices (N - 1 = 63 depth segments)
//   Distance distribution (zero-anchored exponential, exact analytical inverse):
//     d(u) = maxDistance * (exp(K * u) - 1) / (exp(K) - 1),   u in [0, 1]
//     u(d) = log(1 + clamp(d / maxDistance, 0, 1) * (exp(K) - 1)) / K
//
// Texture Z conventions (size.z = N, segments = N - 1):
//   - Light volume (Pass 2): texel s in [0 .. N-2] holds segment [d(s/(N-1)), d((s+1)/(N-1))]
//     Unjittered center u = (s + 0.5) / (N - 1) -> history sample W = u * (N - 1) / N.
//   - Integrated volume (Pass 3):
//     Texel 0     = (0, 0, 0, 1)  at d = 0
//     Texel k     = integral [0, d(k/(N-1))]  for k in [1 .. N-1]
//     Apply pass lookup W = (u * (N - 1) + 0.5) / N  (exact half-texel aligned).
// ===========================================================================

const float FOG_PI = 3.14159265359;
const float FOG_NO_GEOMETRY_DISTANCE = 1.0e30;
const float FOG_OCCLUDED_SENTINEL = -2.0;
const float FOG_EXP_K = 4.2;
const float FOG_EXP_SCALE = 65.6863310409; // exp(4.2) - 1.0
const float FOG_INV_EXP_K = 1.0 / 4.2;

// TLAS cull mask for volumetric fog & light ray queries (WorldGeometry.cpp):
//   OPAQUE (0xFF), OMM foliage (0xFF), WATER (0xFF, FORCE_NO_OPAQUE),
//   ENTITY (0xFF), DH far (0xFE), ALPHA glass (0xFB, FORCE_NO_OPAQUE) -> bit 3 = 1
//   PARTICLE (0xF7), LOCAL_PLAYER (0x02), HAND (0x04)                 -> bit 3 = 0
// Combined with rayFlags WITHOUT gl_RayFlagsOpaqueEXT:
//   - Solid terrain/blocks & opaque OMM leaf micro-triangles BLOCK light
//   - Glass windows & water (FORCE_NO_OPAQUE) LET light pass through
//   - Hand, player body, and particles are completely excluded
// 2026-11-26 (Batch V, Feature 4): 0x18u = world opaque (0x08) | solid-cube leaves (0x10).
const uint FOG_WORLD_CULL_MASK = 0x18u;

float fogNormalizedToDistance(float u, float maxDistance)
{
    const float uc = clamp(u, 0.0, 1.0);
    return maxDistance * (exp(FOG_EXP_K * uc) - 1.0) / FOG_EXP_SCALE;
}

// Keep density and lighting on the same ray for thin, near-camera rain.
float fogRainStability(float sliceStart, vec3 weather)
{
    if(abs(weather.z-1.0) >= 0.25) return 0.0;
    return smoothstep(0.0,0.15,weather.x)*(1.0-smoothstep(12.0,24.0,sliceStart));
}

float fogSliceBoundaryDistance(int boundaryIndex, int layers, float maxDistance)
{
    const float segments = float(max(layers - 1, 1));
    const float u = clamp(float(boundaryIndex) / segments, 0.0, 1.0);
    return fogNormalizedToDistance(u, maxDistance);
}

float fogSegmentSampleDistance(int segment, float zOffset01, int layers, float maxDistance)
{
    const float segments = float(max(layers - 1, 1));
    const float u = clamp((float(segment) + zOffset01) / segments, 0.0, 1.0);
    return fogNormalizedToDistance(u, maxDistance);
}

float fogDistanceToSegmentU(float dist, float maxDistance)
{
    const float dNorm = clamp(dist / max(maxDistance, 1.0e-3), 0.0, 1.0);
    return clamp(log(1.0 + dNorm * FOG_EXP_SCALE) * FOG_INV_EXP_K, 0.0, 1.0);
}

// Texel s center in light history 3D texture (size.z = layers) corresponds to
// segment u = (s + 0.5) / (layers - 1). Solving (s + 0.5) / layers = w gives:
//   w = u * (layers - 1) / layers.
float fogDistanceToLightHistoryW(float dist, float maxDistance, int layers)
{
    const float u = fogDistanceToSegmentU(dist, maxDistance);
    const float segments = float(max(layers - 1, 1));
    return u * (segments / float(max(layers, 1)));
}

// Texel k center in integrated 3D texture (size.z = layers) holds integral up to
// boundary u = k / (layers - 1), with k = 0 exact neutral (0,0,0,1) at d = 0.
float fogDistanceToIntegratedW(float dist, float maxDistance, int layers)
{
    const float u = fogDistanceToSegmentU(dist, maxDistance);
    const float segments = float(max(layers - 1, 1));
    return (u * segments + 0.5) / float(max(layers, 1));
}

// Reconstruct world-space ray direction for screen UV in [0, 1]^2.
vec3 fogWorldRayDirection(vec2 uv, mat4 projInverse, mat4 viewInverse)
{
    vec2 ndc = uv * 2.0 - 1.0;
    ndc.y = -ndc.y;
    const vec4 viewPos = projInverse * vec4(ndc, 1.0, 1.0);
    const vec3 viewTarget = abs(viewPos.w) > 1.0e-6
        ? (viewPos.xyz / viewPos.w) : viewPos.xyz;
    return normalize((viewInverse * vec4(normalize(viewTarget), 0.0)).xyz);
}

// Reversed-Z sceneDepth (0.0 = sky/miss, 1.0 = near) -> linear distance along ray.
float fogSceneDistanceForDepth(vec2 uv, float depthValue, mat4 projInverse)
{
    if(depthValue <= 1.0e-5)
    {
        return FOG_NO_GEOMETRY_DISTANCE;
    }
    vec2 ndc = uv * 2.0 - 1.0;
    ndc.y = -ndc.y;
    const vec4 viewPos = projInverse * vec4(ndc, depthValue, 1.0);
    if(abs(viewPos.w) <= 1.0e-6)
    {
        return FOG_NO_GEOMETRY_DISTANCE;
    }
    return length(viewPos.xyz / viewPos.w);
}

// Henyey-Greenstein phase function.
float fogPhaseHG(float cosTheta, float g)
{
    const float g2 = g * g;
    const float denom = max(1.0e-4, 1.0 + g2 - 2.0 * g * cosTheta);
    return (1.0 - g2) / (4.0 * FOG_PI * denom * sqrt(denom));
}

// Dual-lobe phase for atmospheric haze: smooth forward scatter + isotropic floor.
float fogPhaseHaze(float cosTheta, float g)
{
    const float gc = clamp(g, 0.0, 0.90);
    return 0.65 * fogPhaseHG(cosTheta, gc) + 0.35 * (1.0 / (4.0 * FOG_PI));
}

// Forward-gated dual-lobe phase for volumetric light shafts:
// crisp forward/diagonal sunbeams while naturally suppressing overhead open-sky back-glow.
float fogPhaseShaft(float cosTheta, float g)
{
    const float gc = clamp(g, 0.45, 0.88);
    const float forwardGate = smoothstep(-0.35, 0.25, cosTheta);
    return (0.84 * fogPhaseHG(cosTheta, gc) + 0.16 * fogPhaseHG(cosTheta, 0.30)) *
        mix(0.18, 1.0, forwardGate);
}

// Broad 2nd-order multi-scattering wrap phase for luminous volumetric shafts.
float fogPhaseShaftBroad(float cosTheta, float g)
{
    const float forwardGate = smoothstep(-0.25, 0.35, cosTheta);
    return fogPhaseHG(cosTheta, clamp(g * 0.50, 0.20, 0.50)) *
        mix(0.15, 1.0, forwardGate);
}

// Screen-space interleaved gradient noise for sub-slice Z dithering.
float fogInterleavedGradientNoise(vec2 pixel, uint frame)
{
    const vec2 p = pixel + float(frame & 1023u) * vec2(5.588238, 5.588238);
    return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715))));
}

// Fast 3D hash -> [0, 1).
float fogHash31(ivec3 p)
{
    uint h = uint(p.x) * 374761393u + uint(p.y) * 668265263u + uint(p.z) * 2147483647u;
    h = (h ^ (h >> 13u)) * 1274126177u;
    h ^= h >> 16u;
    return float(h & 0x00FFFFFFu) * (1.0 / 16777216.0);
}

// Low-discrepancy 3D temporal jitter in [0, 1)^3 using R3 quasirandom sequence.
vec3 fogTemporalJitter3D(ivec3 coord, uint frame)
{
    uint seed = uint(coord.x) * 1973u + uint(coord.y) * 9277u + uint(coord.z) * 26699u;
    seed ^= seed >> 16u;
    seed *= 2246822519u;
    seed ^= seed >> 13u;
    const vec3 base = vec3(
        float(seed & 0x3FFu),
        float((seed >> 10u) & 0x3FFu),
        float((seed >> 20u) & 0x3FFu)
    ) * (1.0 / 1024.0);
    const float f = float(frame & 0x3FFu);
    return fract(base + f * vec3(0.7548776662, 0.5698402910, 0.4301597090));
}

// Keep both passes on the same sample. Exponential far slices span tens
// of blocks; a constant fraction can jump from a roof to the street below.
vec3 fogCellOffset(ivec3 coord, uint frame, float d0, float d1, float strength)
{
    if(strength <= 0.001) return vec3(0.5);
    float lateral = 0.75 * (1.0 - smoothstep(12.0, 64.0, d0));
    float depth = min(0.85, 0.75 / max(d1 - d0, 0.001));
    return vec3(0.5) + (fogTemporalJitter3D(coord, frame) - 0.5)
        * vec3(lateral, lateral, depth) * clamp(strength, 0.0, 1.0);
}

// Smooth 3D value noise in [0, 1].
float fogValueNoise3D(vec3 p)
{
    const ivec3 i = ivec3(floor(p));
    vec3 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);

    const float n000 = fogHash31(i + ivec3(0, 0, 0));
    const float n100 = fogHash31(i + ivec3(1, 0, 0));
    const float n010 = fogHash31(i + ivec3(0, 1, 0));
    const float n110 = fogHash31(i + ivec3(1, 1, 0));
    const float n001 = fogHash31(i + ivec3(0, 0, 1));
    const float n101 = fogHash31(i + ivec3(1, 0, 1));
    const float n011 = fogHash31(i + ivec3(0, 1, 1));
    const float n111 = fogHash31(i + ivec3(1, 1, 1));

    const float nx00 = mix(n000, n100, f.x);
    const float nx10 = mix(n010, n110, f.x);
    const float nx01 = mix(n001, n101, f.x);
    const float nx11 = mix(n011, n111, f.x);

    const float nxy0 = mix(nx00, nx10, f.y);
    const float nxy1 = mix(nx01, nx11, f.y);
    return mix(nxy0, nxy1, f.z);
}

// Lightweight 2-octave 3D fBm in [0, 1] for organic volumetric fog wisps.
float fogFbm3D(vec3 p)
{
    const float a = fogValueNoise3D(p);
    const float b = fogValueNoise3D(p * 2.03 + vec3(13.7, -5.3, 9.1));
    return a * 0.67 + b * 0.33;
}

// Bidirectional depth weight for 2x2 froxel bilinear lookup:
// - Sky pixels must hit tiles containing sky or reaching maxDistance (prevents dark sky silhouettes).
// - Solid/LOD pixels reject foreground-clipped tiles AND suppress pure-background sky tiles.
float fogScreenTapDepthWeightEx(
    float lookupDistance,
    bool isSolidGeometry,
    float maxDistance,
    float tileMinDist,
    float tileMaxDist,
    float tileHasSky)
{
    if(!isSolidGeometry)
    {
        const float silSoft = mix(0.22, 1.0,
            smoothstep(maxDistance * 0.15, maxDistance * 0.65, tileMinDist));
        if(tileHasSky > 0.5)
        {
            return silSoft;
        }
        return smoothstep(maxDistance * 0.90, maxDistance * 0.99, tileMaxDist) * silSoft;
    }
    const float farValid = smoothstep(
        lookupDistance * 0.78,
        lookupDistance * 0.97,
        tileMaxDist);
    const float bgExcess = smoothstep(
        lookupDistance * 1.10 + 0.6,
        lookupDistance * 1.38 + 2.2,
        tileMinDist);
    const float nearCompat = 1.0 - bgExcess;
    const float silPrefer = mix(0.22, 1.0,
        smoothstep(lookupDistance * 0.25, lookupDistance * 0.68, tileMinDist));
    return farValid * nearCompat * silPrefer;
}

float fogScreenTapDepthWeight(
    float lookupDistance,
    bool isSolidGeometry,
    float tileMinDist,
    float tileMaxDist)
{
    return fogScreenTapDepthWeightEx(
        lookupDistance, isSolidGeometry, max(tileMaxDist, 256.0),
        tileMinDist, tileMaxDist, 1.0);
}

const float FOG_LOD_END = 4096.0;
#ifdef FOG_LOD_TERRAIN
#include "fog_lod_terrain.glsl"
#endif

// Shared Far/LOD Distance Attenuation Fog + Sparse Far-Field Clump Fog (团雾 on LOD).
// Shared 1:1 between fog_screen_apply.comp and rr_guide_relax.comp so Color and DLSS-RR
// guides always see identical far-field transmittance (zero silhouette mismatch).
void fogEvalFarLodMedium(
    vec3 cameraPos,
    vec3 worldDir,
    float sceneDistance,
    float startDistance,
    float lodStartDist,
    float farVisScale,
    float effectiveDensity,
    float bandBottom,
    float bandTop,
    float rain,
    float rainBoost,
    float dawnBoost,
    float sunElev,
    float shapeStrength,
    float curlStrength,
    float farCloudCov,
    float cloudFogCoupling,
    vec2 windDir,
    float windSpd,
    float timeSec,
    out float outDistTau,
    out float outClumpTau,
    out float outClumpDist
#ifdef FOG_LOD_SUN
    , out vec2 sunVisibility
#endif
)
{
#ifdef FOG_LOD_SUN
    // x = smooth haze, y = clumps. Never change extinction or RR guides.
    sunVisibility=vec2(1.0);
    float hazeIntegral=0.0;
    float blockedHaze=0.0;
    float blockedClumps=0.0;
#endif
    outDistTau = 0.0;
    outClumpTau = 0.0;
    outClumpDist = sceneDistance;

    // 1) Distance attenuation fog: strictly on LOD in clear weather; pulls closer softly in rain.
    const float clearFarStart = max(startDistance, lodStartDist);
    const float rainFarStart = min(clearFarStart, 88.0);
    const float farStart = max(startDistance, mix(clearFarStart, rainFarStart, rain * 0.72));
    if(sceneDistance <= farStart * 0.85)
    {
        return;
    }

    const float dB = min(sceneDistance, 8192.0);
    const float goldenW = smoothstep(-0.14, 0.02, sunElev) * (1.0 - smoothstep(0.10, 0.30, sunElev));
    const float dawnFactor = mix(1.0, clamp(dawnBoost, 1.0, 3.0), goldenW);
    const float rainFarMul = mix(1.0, 1.0 + max(rainBoost - 1.0, 0.0) * 0.55, rain);
    // LOD surfaces already carry sky LUT aerial perspective. Keep a lighter
    // lowland layer in clear air and restore the full medium in heavy rain.
    const float lodFogScale = mix(0.24, 1.0, smoothstep(0.0, 1.0, rain));

    if(dB > farStart)
    {
        const float dA = farStart;
        const float segLen = max(dB - dA, 0.0);
        const float transitionW = max(farStart * 0.32, 56.0);
        const float entryScale = smoothstep(farStart, farStart + transitionW, dB);

        const float refY = clamp(max(bandBottom, 62.0), 56.0, 118.0);
        const float scaleH = mix(64.0, 140.0, rain);
        const float invScaleH = 1.0 / scaleH;

        const float yA = cameraPos.y + worldDir.y * dA;
        const float yB = cameraPos.y + worldDir.y * dB;
        const float hA = max(yA - refY, 0.0);
        const float hB = max(yB - refY, 0.0);
        const float expA = exp(-hA * invScaleH);
        const float expB = exp(-hB * invScaleH);
        const float bDy = worldDir.y * invScaleH;
        float heightIntegral;
        if(abs(bDy * segLen) > 1.0e-3 && yA >= refY && yB >= refY)
        {
            heightIntegral = max((expA - expB) / bDy, 0.0);
        }
        else
        {
            heightIntegral = 0.5 * (expA + expB) * segLen;
        }

#ifdef FOG_LOD_SUN
        hazeIntegral=heightIntegral;
#endif
        const float sigmaFar = (0.24 * lodFogScale / max(farVisScale, 128.0)) *
            clamp(effectiveDensity / 2.0, 0.20, 2.5) *
            rainFarMul * mix(1.0, dawnFactor, 0.50) *
            (1.0 + farCloudCov * cloudFogCoupling * 0.25);
        outDistTau = clamp(sigmaFar * heightIntegral * entryScale, 0.0, 12.0);
    }

    // 2) Sparse Far-Field Clump Fog (偶尔浮现在远景 LOD 山谷/山腰上的独立雾团):
    // Fixed intervals keep the foreground samples independent of background depth.
    bool useClumps=shapeStrength>0.01 && effectiveDensity>0.001;
#ifdef FOG_LOD_SUN
    bool cloudShafts=s_lodCloudGap.x>0.0 && outDistTau>0.0;
    if(useClumps || cloudShafts)
#else
    if(useClumps)
#endif
    {
        const float dClumpStart = max(farStart * 0.85, 130.0);
        const float dClumpEnd = min(sceneDistance, FOG_LOD_END);
        if(dClumpEnd > dClumpStart + 8.0)
        {
            const float span = dClumpEnd - dClumpStart;
            const vec2 driftXZ = windDir * (timeSec * 0.85 * max(windSpd, 0.25));
            const float timeBreath = timeSec * 0.006;
            const float clumpScale = lodFogScale * mix(0.0020, 0.0028, rain) *
                clamp(effectiveDensity / 2.2, 0.30, 2.0) *
                shapeStrength * rainFarMul * mix(1.0, dawnFactor, 0.45);
            const float macroLow = mix(0.57, 0.43, rain);
            const float macroHigh = mix(0.80, 0.74, rain);
            const float heightDecay = mix(38.0, 62.0, rain);
            const float curlAmt = clamp(curlStrength, 0.0, 2.0) * 0.45;

            float tauSum = 0.0;
            float distWeightSum = 0.0;
            float distAcc = 0.0;

#ifdef FOG_LOD_TERRAIN
            bool haveTerrain = fogLod.depth[65536] > 0.5;
            vec2 gridOrigin = fract(cameraPos.xz/32.0) + vec2(79.484375);
            vec2 outerOrigin = fract(cameraPos.xz/64.0) + vec2(79.4921875);
#endif
            // Fixed bins; full interval length for opacity, clipped last bin.
            float split = max(dClumpStart,2048.0);
            float nearStep = (split-dClumpStart)/32.0;
#ifdef FOG_LOD_SUN
            // Project once per ray. Adjacent short bins share one filtered
            // lookup; long bins get one each. No additional march.
            vec2 slope=(worldDir.xz-worldDir.y*s_lodSunSlope)/(float(LOD_CLOUD_SIZE)*LOD_CLOUD_PITCH);
            vec2 plane=s_lodPlaneOrigin/(float(LOD_CLOUD_SIZE)*LOD_CLOUD_PITCH);
            float cloudBlock=0.0;
#endif
            for(int i = 0; i < 48; ++i)
            {
                if(i<32 && nearStep<=0.0) continue;
                float offset = i<32 ? float(i)*nearStep : split-dClumpStart+float(i-32)*128.0;
                float ds = min(i<32 ? nearStep : 128.0,span-offset);
                if(ds <= 0.0) break;
                float t = dClumpStart + offset + 0.5*ds;
                vec3 p = cameraPos + worldDir*t;
                float hBand = smoothstep(24.0,56.0,p.y)*exp(-max(p.y-78.0,0.0)/heightDecay);
                float affinity = 0.0;
                float bank = 0.0;
#ifdef FOG_LOD_SUN
                float shadow=0.0;
#endif
#ifdef FOG_LOD_TERRAIN
                if(haveTerrain) {
                    float blend = smoothstep(1856.0,2304.0,t);
                    vec4 land = vec4(0);
                    if(blend < 1.0) land = fogTerrainAt(gridOrigin + worldDir.xz*(t/32.0),0);
                    if(blend > 0.0) land = mix(land,fogTerrainAt(outerOrigin + worldDir.xz*(t/64.0),1),blend);
                    land.xyw /= max(land.z,0.001);
                    float above = p.y-land.x;
                    float layer = smoothstep(-12.0,2.0,above) *
                        exp(-max(above-4.0,0.0)/mix(24.0,48.0,rain));
                    float confidence = smoothstep(0.0,1.0,land.z);
#ifdef FOG_LOD_SUN
                    shadow=fogMountainShadow(land.w,above,confidence,blend);
#endif
                    affinity = confidence*clamp(land.y,0.0,1.0);
                    // Flat water peaks at 0.48. Only sheltered terrain
                    // gets a persistent, wind-modulated bank under the wisps.
                    bank = confidence*smoothstep(0.50,1.40,land.y);
                    hBand = mix(hBand,layer*land.y,confidence);
                }
#endif
#ifdef FOG_LOD_SUN
                if(cloudShafts && (i>=32 || (i&1)==0)) {
                    float sampleT=i>=32 ? t : dClumpStart+offset+0.5*min(2.0*nearStep,span-offset);
                    cloudBlock=lodCloudBlock(plane+slope*sampleT);
                }
                // Independent occluders multiply in transmission, never add.
                shadow+=(1.0-shadow)*cloudBlock*
                    smoothstep(0.0,96.0,max(cam.cloudParams0.x,96.0)-p.y);
                if(shadow>0.0) {
                    float covered=clamp(t+0.5*ds-farStart,0.0,ds);
                    float h=max(p.y-clamp(max(bandBottom,62.0),56.0,118.0),0.0);
                    blockedHaze+=shadow*covered*exp(-h/mix(64.0,140.0,rain));
                }
#endif
                if(useClumps && hBand > 0.02)
                {
                    const vec3 pMacro = vec3(
                        (p.x + driftXZ.x) * (1.0 / 420.0),
                        p.y * (1.0 / 110.0) + timeBreath,
                        (p.z + driftXZ.y) * (1.0 / 420.0));
                    const float macroN = fogValueNoise3D(pMacro);
                    // Even a sheltered valley needs noise; avoid a uniform layer.
                    const float pocket = smoothstep(macroLow, macroHigh, macroN + 0.14*affinity);
                    float structure = bank*mix(0.55,1.55,macroN)*mix(1.0,0.28,rain);
                    if(pocket > 0.002)
                    {
                        const vec3 pDetail = vec3(
                            (p.x + driftXZ.x * 1.2) * (1.0 / 140.0),
                            p.y * (1.0 / 48.0),
                            (p.z + driftXZ.y * 1.2) * (1.0 / 140.0));
                        const float warp = (fogValueNoise3D(pDetail * 0.8 + vec3(5.7, 1.3, -4.2)) - 0.5) * curlAmt;
                        const float dN = fogFbm3D(pDetail + vec3(warp, warp * 0.25, -warp));
                        const float puff = smoothstep(0.34, 0.76, dN);
                        structure += pocket*puff;
                    }
                    float dTau = clumpScale*hBand*structure*ds;
#ifdef FOG_LOD_SUN
                    // Front-to-back extinction within the bank; a hidden
                    // foreground layer must attenuate the lit layers behind.
                    if(shadow>0.0 && dTau>0.0)
                        blockedClumps+=shadow*exp(-tauSum)*(1.0-exp(-dTau));
#endif
                    tauSum += dTau;
                    distAcc += t*dTau;
                    distWeightSum += dTau;
                }
            }

            const float endGate = smoothstep(dClumpStart, dClumpStart + 80.0, dClumpEnd);
            outClumpTau = clamp(tauSum * endGate, 0.0, 4.5);
#ifdef FOG_LOD_SUN
            if(blockedHaze>0.0)
                sunVisibility.x=1.0-clamp(blockedHaze/max(hazeIntegral,0.001),0.0,1.0);
            if(blockedClumps>0.0)
                sunVisibility.y=1.0-clamp(blockedClumps/max(1.0-exp(-tauSum),1e-5),0.0,1.0);
#endif
            if(distWeightSum > 1.0e-5)
            {
                outClumpDist = distAcc / distWeightSum;
            }
        }
    }
}

// Effective single-scattering albedo for DLSS-RR diffuse albedo guide modulation.
vec3 fogEffectiveGuideAlbedo(vec4 fogOpticsParams)
{
    vec3 fogTint = fogOpticsParams.yzw;
    if(dot(fogTint, fogTint) < 0.01)
    {
        fogTint = vec3(1.0);
    }
    else
    {
        fogTint = clamp(fogTint, vec3(0.5), vec3(1.5));
    }
    const float tintLum = max(dot(fogTint, vec3(0.2126, 0.7152, 0.0722)), 0.25);
    return clamp(fogTint * (0.90 / tintLum), vec3(0.10), vec3(0.96));
}

#endif
