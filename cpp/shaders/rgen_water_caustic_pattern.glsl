// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// ---- Shared analytical & photon-splat water caustic pattern modulation ------
// Zero-ray, zero-local-array shared evaluator used by both:
//   1. Above-water refracted water receiver path (rgen_water_receiver.glsl)
//   2. Underwater primary opaque direct-sun path (rgen_main_body.glsl)

#ifndef WATER_HEIGHT_OPTICS
#define WATER_HEIGHT_OPTICS 1
#endif

// Signed displacement for optical thickness only. Never move geometry
// or the camera ray, and skip height data beyond the near field.
float waterOpticalHeight(vec2 xz, float distanceToCamera)
{
#if WATER_HEIGHT_OPTICS
    if(cam.waterFftParams.y > 0.0 && cam.waterFftParams2.z > 0.0 && distanceToCamera < 24.0)
    {
        float fade = 1.0 - smoothstep(10.0, 24.0, distanceToCamera);
        float h = waterSwellMoments(xz, 0.0).x *
            (WATER_FFT_TOTAL_GAIN * cam.waterFftParams2.z);
        return fade * h * inversesqrt(1.0 + 25.0 * h * h);
    }
#endif
    return 0.0;
}

#ifndef WATER_CAUSTIC_UNIFIED_MODULATION
#define WATER_CAUSTIC_UNIFIED_MODULATION 1
#endif
#ifndef WATER_UNDERWATER_PRIMARY_CAUSTICS
#define WATER_UNDERWATER_PRIMARY_CAUSTICS 1
#endif
// 2026-12-25: Restore 1024^2 photon-splatted waterCausticMap as the primary
// energy-conserving cellular honeycomb caustic network. Demote projectSolarSwell
// from singular det(I - kJ)=0 contour lines to smooth fold-free macro-swell warp
// + monotonic broad light undulation (world-stable, shallow->deep softening).
#ifndef WATER_CAUSTIC_SPLAT_PRIMARY
#define WATER_CAUSTIC_SPLAT_PRIMARY 1
#endif
// 2026-12-14 HPWater 焦散重做：移除反向漂移旋转假网格叠加（回退置 1），
// 改由真实 2:1 光子泼溅 + HPWater 折射色散 + 交互波 2x2 Hessian 雅可比真聚焦承担。
#ifndef WATER_CAUSTIC_CRISP_FILAMENT_MESH
#define WATER_CAUSTIC_CRISP_FILAMENT_MESH 0
#endif
#ifndef WATER_CAUSTIC_HP_DISPERSION
#define WATER_CAUSTIC_HP_DISPERSION 1
#endif
#ifndef WATER_CAUSTIC_HP_INTERACTION
#define WATER_CAUSTIC_HP_INTERACTION 1
#endif
#ifndef WATER_CAUSTIC_DEPTH_FOCUS
#define WATER_CAUSTIC_DEPTH_FOCUS 1
#endif
#ifndef WATER_CAUSTIC_DRIFT_AND_DEPTH_SYNC
#define WATER_CAUSTIC_DRIFT_AND_DEPTH_SYNC 1
#endif
#ifndef WATER_CAUSTIC_FAST_INTERACTION_LENS
#define WATER_CAUSTIC_FAST_INTERACTION_LENS 1
#endif
#ifndef WATER_CAUSTIC_GRAZING_CLAMP
#define WATER_CAUSTIC_GRAZING_CLAMP 0
#endif

const float WATER_CAUSTIC_MAX_DISTANCE = 96.0;
const float WATER_CAUSTIC_GRAZING_LO = 0.10;
const float WATER_CAUSTIC_GRAZING_HI = 0.34;
const float WATER_CAUSTIC_GRAZING_MAX_BLEND = 0.85;
const float WATER_CAUSTIC_GRAZING_LOD_BOOST = 2.0;

float causticGrazingBlend(float refractedSunY)
{
#if WATER_CAUSTIC_GRAZING_CLAMP
    return (1.0 - smoothstep(
        WATER_CAUSTIC_GRAZING_LO,
        WATER_CAUSTIC_GRAZING_HI,
        refractedSunY)) * WATER_CAUSTIC_GRAZING_MAX_BLEND;
#else
    return 0.0;
#endif
}

float waterCausticMapLodFromProj(
    vec3 receiverPos,
    float rayDistance,
    float projScale)
{
    if(projScale <= 0.0)
    {
        return 0.0;
    }
    const float tilePeriod = max(cam.waterFftParams.x, 1.0e-3);
    const float texelWorld = tilePeriod / 1024.0;
    const float lodBias = -1.25;
    const float maxLod = 5.5;
    vec3 toCam = receiverPos - cam.viewInverse[3].xyz;
    float dist = max(length(toCam), 1.0e-3);
    float noV = max(abs(toCam.y) / dist, 0.04);
    float worldPerPixel = max(rayDistance, 1.0e-3) / (projScale * noV);
    return clamp(
        log2(max(worldPerPixel / texelWorld, 1.0e-4)) + lodBias,
        0.0,
        maxLod);
}

// Reverse-project the sun through the actual low-frequency wave field.
#if WATER_CAUSTIC_SPLAT_PRIMARY
vec3 solarSwellPrepared(vec2 p, mat2 axes, float invSpacing, float spacing, float gain, float time, float footprint)
{
    // Project only the broad bands, in the same wind frame as the surface.
    vec3 field = primarySea((p * invSpacing) * axes, time, footprint);
    vec4 wave = swellSample(field, axes, gain);
    return vec3(wave.x * spacing, wave.yz);
}
vec2 solarOffset(vec3 w, vec3 light, vec3 flatSun, float effDepth)
{
    vec3 n = normalize(vec3(-w.y, 1.0, -w.z));
    vec3 ray = -refract(-light, n, 1.0 / 1.33);
    vec2 shift = ray.xz / max(ray.y, 0.45) * max(effDepth + w.x * 0.35, 0.02)
                 - flatSun.xz * (effDepth / max(flatSun.y, 0.06));
    return shift * inversesqrt(1.0 + dot(shift, shift) * 0.45);
}
vec3 projectSolarSwell(inout vec2 source, float height, float depth, vec3 light, vec3 flatSun, float dispersion)
{
    float spacing = swellSpacing();
    // Use world-stable swellBiome (no camera-distance swellExposure coupling)
    // and damp macro swells in ankle-deep shoreline water.
    float depthSwellMask = smoothstep(0.45, 3.0, depth);
    float gain = 1.17 * swellIntensity(swellBiome(vec3(source.x, height, source.y), 0.29)) / spacing;
    if(gain < 0.001 || depthSwellMask <= 0.001) return vec3(1.0);
    vec2 wind = windDirXZ();
    mat2 axes = mat2(wind, vec2(-wind.y, wind.x));
    float invSpacing = 1.0 / spacing;
    float swellClock = swellTimeSeconds();
    float fp = 0.55 * invSpacing;
    // Saturated effective depth prevents linear Jacobian blow-up across deeper
    // steps while keeping refraction undulation coherent with overhead swells.
    float effDepth = (3.0 * depth) / (depth + 2.5);
    float stepSize = 0.45 * spacing;
    vec2 a = solarOffset(solarSwellPrepared(source, axes, invSpacing, spacing, gain, swellClock, fp), light, flatSun, effDepth);
    vec2 b = solarOffset(solarSwellPrepared(source + vec2(stepSize, 0.0), axes, invSpacing, spacing, gain, swellClock, fp), light, flatSun, effDepth);
    vec2 c = solarOffset(solarSwellPrepared(source + vec2(0.0, stepSize), axes, invSpacing, spacing, gain, swellClock, fp), light, flatSun, effDepth);
    // Gentle fold-free refraction warp so the photon-splat honeycomb rides the
    // visible overhead swells without tearing across 1-block terrain steps.
    source += a * (0.35 * depthSwellMask);
    // Monotonic, non-singular broad swell illumination from trace(J):
    // convex crest => div > 0 (brighter), concave trough => div < 0 (dimmer).
    // Never crosses zero like det(I - kJ)=0, eliminating hollow double-line worms.
    float div = (b.x - a.x + c.y - a.y) / stepSize;
    float broadMod = 1.0 + (0.28 * depthSwellMask) * (div / (1.0 + 0.65 * abs(div)));
    return vec3(clamp(broadMod, 0.72, 1.34));
}
#else
// Three slope samples give a local refraction Jacobian, without view parallax.
vec3 solarSwell(vec2 p,mat2 axes,float spacing,float gain,float t)
{
    vec3 field=primarySea((p/spacing)*axes,t,0.10/spacing);
    vec4 wave=swellSample(field,axes,gain);
    return vec3(wave.x*spacing,wave.yz);
}
vec2 solarOffset(vec3 w,vec3 light,vec3 flatSun,float depth)
{
    vec3 n=normalize(vec3(-w.y,1.0,-w.z));
    vec3 ray=-refract(-light,n,1.0/1.33);
    vec2 shift=ray.xz/max(ray.y,0.45)*max(depth+w.x,0.02)
                 -flatSun.xz*(depth/flatSun.y);
    return shift*inversesqrt(1.0+dot(shift,shift)*0.45);
}
vec3 projectSolarSwell(inout vec2 source,float height,float depth,vec3 light,vec3 flatSun,float dispersion)
{
    float spacing=swellSpacing();
    float gain=1.17*swellIntensity(swellExposure(vec3(source.x,height,source.y)))/spacing;
    if(gain<0.001) return vec3(1.0);
    vec2 wind=windDirXZ();
    mat2 axes=mat2(wind,vec2(-wind.y,wind.x));
    float t=swellTimeSeconds();
    // Measure convergence across a broader patch to reject tiny folds.
    float stepSize=0.21*spacing;
    vec2 a=solarOffset(solarSwell(source,axes,spacing,gain,t),light,flatSun,depth);
    vec2 b=solarOffset(solarSwell(source+vec2(stepSize,0),axes,spacing,gain,t),light,flatSun,depth);
    vec2 c=solarOffset(solarSwell(source+vec2(0,stepSize),axes,spacing,gain,t),light,flatSun,depth);
    source+=a;
    // Approximate wavelength-dependent bending with the same three slope samples.
    // det(I - kJ) = 1 - k trace(J) + k^2 det(J). Green keeps the original focus.
    mat2 J=mat2(b-a,c-a)/stepSize;
    vec3 k=vec3(1.0)+vec3(-0.095,0.0,0.095)*dispersion;
    vec3 area=1.0-k*(J[0].x+J[1].y)+k*k*determinant(J);
    return clamp(inversesqrt(area*area+0.09)*1.04403,0.48,2.7);
}
#endif

vec3 evaluateWaterCausticModulation(
    vec3 receiverWorldPos,
    vec3 receiverNormal,
    float waterSurfaceY,
    vec3 sunDirection,
    float receiverRayDistance
)
{
    const float WATER_IOR = 1.33;
    const float WATER_CAUSTIC_STRENGTH = waterStyleCausticStrength();

    if(WATER_CAUSTIC_STRENGTH <= 0.001 ||
       sunDirection.y <= 0.02 ||
       cam.waterSimSurfaceAndOrigin.w <= 0.0)
    {
        return vec3(1.0);
    }

    const float waterDepth = max(waterSurfaceY - receiverWorldPos.y, 0.0);
    const float maxDist = WATER_CAUSTIC_MAX_DISTANCE * perfL10WaterAdaptiveScale();
    if(waterDepth < 0.06 || receiverRayDistance >= maxDist)
    {
        return vec3(1.0);
    }

    vec3 L = normalize(sunDirection);
    vec3 incomingWaterSun = refract(-L, vec3(0.0, 1.0, 0.0), 1.0 / WATER_IOR);
    if(dot(incomingWaterSun, incomingWaterSun) < 1.0e-6)
    {
        return vec3(1.0);
    }

    vec3 receiverToSun = normalize(-incomingWaterSun);
    if(receiverToSun.y <= 0.02 || dot(normalize(receiverNormal), receiverToSun) <= 0.0)
    {
        return vec3(1.0);
    }

    vec2 flatProjectedWaterXZ =
        receiverWorldPos.xz +
        receiverToSun.xz *
        (waterDepth / max(receiverToSun.y, 0.06));
    const float causticTilePeriod = max(cam.waterFftParams.x, 1.0e-3);
    const float safeRayDistance = max(receiverRayDistance, 1.0e-3);
    const float dispersionEnd = 48.0;
    const float dispersion = clamp(cam.waterParams.y, 0.0, 1.0) *
        (1.0 - smoothstep(0.75 * dispersionEnd, dispersionEnd, safeRayDistance));
    vec3 swellFocus=vec3(1.0);
    if(cam.waterFftParams.y>0.0 && cam.waterStyleParams0.x>0.0)
        swellFocus=projectSolarSwell(flatProjectedWaterXZ,waterSurfaceY,waterDepth,L,receiverToSun,dispersion);
    // water_caustic_map.comp normalizes the flat-ray displacement to one block.
    const float causticRefDepth = 1.0;
    vec2 causticReceiverPlaneXZ =
        flatProjectedWaterXZ -
        receiverToSun.xz * (causticRefDepth / max(receiverToSun.y, 0.06));

    float projScale = float(rtLaunchSize().y) /
        (2.0 * max(tan(cam.cameraParams.z * 0.5), 0.05));
    float causticMapLod = waterCausticMapLodFromProj(
        receiverWorldPos,
        safeRayDistance,
        projScale);

    const float grazingBlend = causticGrazingBlend(receiverToSun.y);
#if WATER_CAUSTIC_GRAZING_CLAMP
    causticMapLod = min(
        causticMapLod + WATER_CAUSTIC_GRAZING_LOD_BOOST * grazingBlend,
        8.0);
#endif
    const float depthDiffusion = clamp(cam.waterParams.z, 0.0, 1.0);
#if WATER_CAUSTIC_DEPTH_FOCUS
#if WATER_CAUSTIC_SPLAT_PRIMARY
    // Shallow water (0.3..2.0 blocks) stays crisp and cellular; deeper beds
    // soften progressively via mip blur into smooth glowing bands.
    float depthFocusLodBoost = smoothstep(1.8, 10.5, waterDepth) *
        (1.35 + 1.45 * depthDiffusion);
#else
    float depthFocusLodBoost = smoothstep(2.5, 12.0, waterDepth) *
        (1.15 + 1.35 * depthDiffusion);
#endif
    causticMapLod = min(causticMapLod + depthFocusLodBoost, 6.5);
#endif

    vec3 naturalDensity3 = vec3(1.0);
    const float causticDispKnob = 0.72 * dispersion;

    if(cam.waterStyleParams0.x > 0.0 && cam.waterFftParams.y > 0.0 && cam.waterFftParams2.w > 0.5)
    {
#if WATER_CAUSTIC_DRIFT_AND_DEPTH_SYNC
        const float causticWaveTime =
            uintBitsToFloat(cam.padding) * clamp(cam.waterFftParams.w, 0.0, 4.0);
        const vec2 causticDrift = -windDirXZ() * 0.0629 * causticWaveTime;
        const vec2 causticUv = causticReceiverPlaneXZ / causticTilePeriod + causticDrift;
        const float causticTexelUv = 1.0 / 1024.0;
#ifndef WATER_R2_PERF_OPT
#define WATER_R2_PERF_OPT 1
#endif
        if(causticDispKnob > 0.001)
        {
            const float horizLen = length(receiverToSun.xz);
            const vec2 sunHorizDir = horizLen > 1.0e-3
                ? (receiverToSun.xz / horizLen)
                : vec2(0.70710678, 0.70710678);
#if WATER_CAUSTIC_HP_DISPERSION
            const float dispTexels = clamp(waterDepth * 2.1, 0.85, 5.5) * causticDispKnob;
            const vec2 dispersionUv = sunHorizDir * (dispTexels * causticTexelUv);
#else
            const float depthDispScale = clamp(waterDepth * 0.28, 0.12, 1.05);
            const vec2 dispersionUv =
                sunHorizDir * (0.42 * depthDispScale * causticDispKnob * causticTexelUv);
#endif
            naturalDensity3 = vec3(
                textureLod(waterCausticMap, causticUv + dispersionUv, causticMapLod).r,
                textureLod(waterCausticMap, causticUv, causticMapLod).r,
                textureLod(waterCausticMap, causticUv - dispersionUv, causticMapLod).r);
        }
        else
        {
            float monoDensity = textureLod(waterCausticMap, causticUv, causticMapLod).r;
            naturalDensity3 = vec3(monoDensity);
        }

#if WATER_CAUSTIC_CRISP_FILAMENT_MESH
        if(safeRayDistance < 42.0)
        {
            const float meshFade = (1.0 - smoothstep(18.0, 42.0, safeRayDistance)) *
                (1.0 - smoothstep(5.0, 12.0, waterDepth));
            if(meshFade > 0.01)
            {
                const vec2 rotUv = vec2(
                    causticUv.x * 0.8910 - causticUv.y * 0.4540,
                    causticUv.x * 0.4540 + causticUv.y * 0.8910
                ) * 2.65 - causticDrift * 1.45;
                const float fineLod = max(causticMapLod - 0.35, 0.0);
                const float fineRaw = textureLod(waterCausticMap, rotUv, fineLod).r;
                const float fineFilament = clamp(
                    0.60 + max(fineRaw - 0.85, 0.0) * 0.85,
                    0.40,
                    2.05);
                const vec3 baseFocus = max(naturalDensity3 - vec3(0.75), vec3(0.0));
                const vec3 wovenMask = clamp(
                    max(naturalDensity3, vec3(fineRaw)) * 0.85,
                    vec3(0.0),
                    vec3(1.0));
                const vec3 wovenDensity = mix(
                    vec3(0.38),
                    vec3(1.0) + baseFocus * fineFilament * 1.05,
                    wovenMask);
                naturalDensity3 = mix(naturalDensity3, wovenDensity, meshFade * 0.72);
            }
        }
#endif
#else
        const float causticTilePeriod = max(cam.waterFftParams.x, 1.0e-3);
        const vec2 causticUv = causticReceiverPlaneXZ / causticTilePeriod;
        const float causticTexelUv = 1.0 / 1024.0;
        const vec2 dispersionUv =
            vec2(0.55, 0.0) * (0.45 * causticTexelUv);
        naturalDensity3 = vec3(
            textureLod(waterCausticMap, causticUv, causticMapLod).r,
            textureLod(waterCausticMap, causticUv + dispersionUv, causticMapLod).r,
            textureLod(waterCausticMap, causticUv - dispersionUv, causticMapLod).r);
#endif
    }

#if WATER_CAUSTIC_SPLAT_PRIMARY
    // Photon-splatted waterCausticMap carries the primary energy-conserving
    // cellular honeycomb; swellFocus adds smooth macro-swell undulation.
    const float waveScaleFade = smoothstep(0.0, 0.8, cam.waterStyleParams0.x);
    naturalDensity3 = mix(vec3(1.0), naturalDensity3, waveScaleFade) * swellFocus;
#else
    // Add signed detail around unit density instead of multiplying peaks.
    // Where swell is absent, keep the shallow-water ripple pattern visible.
    float deep = smoothstep(2.5, 11.0, waterDepth);
    float fineWeight = mix(0.30, 0.085, deep) *
        smoothstep(0.0, 0.8, cam.waterStyleParams0.x) *
        (1.0 - 0.45 * smoothstep(1.05, 2.0, swellFocus.g));
    vec3 detail = naturalDensity3 - 1.0;
    detail /= 1.0 + 0.24 * max(detail, vec3(0.0));
    naturalDensity3 = swellFocus + fineWeight * detail;
#endif
#if WATER_CAUSTIC_FAST_INTERACTION_LENS
#if WATER_R2_PERF_OPT
    if(safeRayDistance < 48.0 && cam.waterSimState.y != 0u && cam.waterSimSurfaceAndOrigin.w > 0.0)
#else
    if(cam.waterSimState.y != 0u && cam.waterSimSurfaceAndOrigin.w > 0.0)
#endif
    {
        float interactionElevationMatch = 1.0 - smoothstep(
            0.65,
            1.50,
            abs(waterSurfaceY - cam.waterSimSurfaceAndOrigin.x)
        );
        if(interactionElevationMatch > 0.0 && cam.waterWaveParams.y > 0.0)
        {
            const float worldTexel = cam.waterSimSurfaceAndOrigin.w;
            const float simWorldSpan = worldTexel * 512.0;
            const vec2 simUv =
                (flatProjectedWaterXZ - cam.waterSimSurfaceAndOrigin.yz) / simWorldSpan;
            if(all(greaterThan(simUv, vec2(0.0))) && all(lessThan(simUv, vec2(1.0))))
            {
                const vec2 simBorder = smoothstep(vec2(0.0), vec2(0.10), simUv) *
                    (1.0 - smoothstep(vec2(0.90), vec2(1.0), simUv));
                const float simBorderMask = simBorder.x * simBorder.y;
                if(simBorderMask > 0.0)
                {
                    const float stateLayer = float(cam.waterSimState.x);
                    const vec2 uvStep = vec2(1.0 / 512.0);
                    const float hC = textureLod(waterSimulationState, vec3(simUv, stateLayer), 0.0).r;
                    const float hL = textureLod(waterSimulationState, vec3(simUv - vec2(uvStep.x, 0.0), stateLayer), 0.0).r;
                    const float hR = textureLod(waterSimulationState, vec3(simUv + vec2(uvStep.x, 0.0), stateLayer), 0.0).r;
                    const float hD = textureLod(waterSimulationState, vec3(simUv - vec2(0.0, uvStep.y), stateLayer), 0.0).r;
                    const float hU = textureLod(waterSimulationState, vec3(simUv + vec2(0.0, uvStep.y), stateLayer), 0.0).r;
                    const float calibration = clamp(cam.waterWaveParams.x, 0.0, 1.0);
                    const float simStrength = clamp(cam.waterWaveParams.y, 0.0, 2.0);
                    const float interactionScale = 1.8 * mix(0.19, 0.5, calibration) * simStrength;
#if WATER_CAUSTIC_HP_INTERACTION
                    // 2026-12-14 交互波真聚焦焦散（1 步逆折射追踪 + 2x2 Hessian 雅可比 + RGB 折射色散环）：
                    // 平水（5 点和 < 1e-5）立即早退，零额外开销；有涟漪/尾迹/落水波时按真实折射透镜聚焦。
                    if(abs(hC) + abs(hL) + abs(hR) + abs(hD) + abs(hU) > 1.0e-5)
                    {
                        const float invDx = 1.0 / max(worldTexel, 1.0e-3);
                        const float invDx2 = invDx * invDx;
                        const vec2 gradH = vec2(hR - hL, hU - hD) * (0.5 * invDx);
                        const float effectiveDepth =
                            clamp(waterDepth, 0.25, 3.6) / max(receiverToSun.y, 0.32);
                        const float baseAlpha =
                            0.25 * (2.0 * interactionScale) * effectiveDepth * 2.2;
                        const vec2 rayShiftXZ = clamp(
                            -gradH * baseAlpha,
                            vec2(-0.65),
                            vec2(0.65));
                        const vec2 srcUv = clamp(
                            simUv + rayShiftXZ / max(simWorldSpan, 1.0e-3),
                            uvStep * 2.0,
                            vec2(1.0) - uvStep * 2.0);

                        const float sC  = textureLod(waterSimulationState, vec3(srcUv, stateLayer), 0.0).r;
                        const float sL  = textureLod(waterSimulationState, vec3(srcUv + vec2(-uvStep.x,  0.0), stateLayer), 0.0).r;
                        const float sR  = textureLod(waterSimulationState, vec3(srcUv + vec2( uvStep.x,  0.0), stateLayer), 0.0).r;
                        const float sD  = textureLod(waterSimulationState, vec3(srcUv + vec2( 0.0, -uvStep.y), stateLayer), 0.0).r;
                        const float sU  = textureLod(waterSimulationState, vec3(srcUv + vec2( 0.0,  uvStep.y), stateLayer), 0.0).r;
                        const float sDL = textureLod(waterSimulationState, vec3(srcUv + vec2(-uvStep.x, -uvStep.y), stateLayer), 0.0).r;
                        const float sDR = textureLod(waterSimulationState, vec3(srcUv + vec2( uvStep.x, -uvStep.y), stateLayer), 0.0).r;
                        const float sUL = textureLod(waterSimulationState, vec3(srcUv + vec2(-uvStep.x,  uvStep.y), stateLayer), 0.0).r;
                        const float sUR = textureLod(waterSimulationState, vec3(srcUv + vec2( uvStep.x,  uvStep.y), stateLayer), 0.0).r;

                        const float Hxx = (sL + sR - 2.0 * sC) * invDx2;
                        const float Hzz = (sD + sU - 2.0 * sC) * invDx2;
                        const float Hxz = (sUR - sUL - sDR + sDL) * (0.25 * invDx2);

                        const float dispFrac = 0.144 * dispersion;
                        const float aR = baseAlpha * (1.0 - dispFrac);
                        const float aG = baseAlpha;
                        const float aB = baseAlpha * (1.0 + dispFrac);

                        const float epsReg2 = 0.10 * 0.10;
                        const float flatNorm = sqrt(1.0 + epsReg2);

                        const float detR = (1.0 + aR * Hxx) * (1.0 + aR * Hzz) - (aR * Hxz) * (aR * Hxz);
                        const float detG = (1.0 + aG * Hxx) * (1.0 + aG * Hzz) - (aG * Hxz) * (aG * Hxz);
                        const float detB = (1.0 + aB * Hxx) * (1.0 + aB * Hzz) - (aB * Hxz) * (aB * Hxz);

                        const float rawR = flatNorm * inversesqrt(detR * detR + epsReg2);
                        const float rawG = flatNorm * inversesqrt(detG * detG + epsReg2);
                        const float rawB = flatNorm * inversesqrt(detB * detB + epsReg2);

                        const vec3 interactDensity3 = vec3(
                            rawR > 1.0 ? (1.0 + 3.4 * (1.0 - exp(-(rawR - 1.0) / 3.4))) : max(rawR, 0.28),
                            rawG > 1.0 ? (1.0 + 3.4 * (1.0 - exp(-(rawG - 1.0) / 3.4))) : max(rawG, 0.28),
                            rawB > 1.0 ? (1.0 + 3.4 * (1.0 - exp(-(rawB - 1.0) / 3.4))) : max(rawB, 0.28));

                        const float interactMask = simBorderMask * interactionElevationMatch *
                            (1.0 - smoothstep(38.0, 48.0, safeRayDistance));
                        const vec3 interactMod = mix(vec3(1.0), interactDensity3, interactMask);
                        naturalDensity3 = naturalDensity3 * interactMod
                                        + max(interactMod - vec3(1.0), vec3(0.0)) * 0.35;
                    }
#else
                    float laplacian =
                        (hL + hR + hD + hU - 4.0 * hC) / max(worldTexel * worldTexel, 1.0e-4);
                    float effectiveDepth =
                        clamp(waterDepth, 0.25, 2.5) / max(receiverToSun.y, 0.35);
                    float convergence =
                        -laplacian * (0.248 * 2.0 * interactionScale) * effectiveDepth * 0.35;
                    float rippleExcess = convergence > 0.0
                        ? 2.5 * (1.0 - exp(-convergence / 2.5))
                        : max(convergence, -0.4);
                    naturalDensity3 +=
                        vec3(rippleExcess * simBorderMask * interactionElevationMatch);
#endif
                }
            }
        }
    }
#endif

#if WATER_CAUSTIC_GRAZING_CLAMP
    naturalDensity3 = mix(naturalDensity3, vec3(1.0), grazingBlend);
#endif

    if(depthDiffusion > 0.001)
    {
#if WATER_CAUSTIC_SPLAT_PRIMARY
        naturalDensity3 = mix(naturalDensity3, vec3(1.0),
            depthDiffusion * (1.0 - exp(-max(waterDepth - 0.75, 0.0) * 0.22)));
#elif WATER_CAUSTIC_DEPTH_FOCUS
        naturalDensity3 = mix(naturalDensity3, vec3(1.0),
            depthDiffusion * (1.0 - exp(-waterDepth * 0.26)));
#else
        naturalDensity3 = mix(naturalDensity3, vec3(1.0),
            depthDiffusion * (1.0 - exp(-waterDepth * 0.45)));
#endif
    }

#if WATER_CAUSTIC_SPLAT_PRIMARY
    // Keep the unsplit green channel as the exact luminance anchor; allow subtle
    // prismatic red/cyan fringes along filament edges while keeping cusp cores white.
    const float center = naturalDensity3.g;
    const float peak = max(center, max(naturalDensity3.r, naturalDensity3.b));
    const float shoulder = smoothstep(0.95, 1.35, peak) *
        (1.0 - smoothstep(2.20, 4.20, center));
    const vec3 chroma = naturalDensity3 - vec3(center);
    naturalDensity3 = vec3(center) + clamp(chroma * 0.55, vec3(-0.38), vec3(0.38))
        * (shoulder * smoothstep(0.0, 0.18, dispersion));

    const float distFade = 1.0 - smoothstep(maxDist * 0.72, maxDist, safeRayDistance);
    const float shallowRamp = smoothstep(0.06, 0.42, waterDepth);
    const float troughEffect = min(clamp(WATER_CAUSTIC_STRENGTH, 0.0, 1.35) * 0.70, 0.84)
        * shallowRamp * distFade;
    const vec3 troughMod = mix(
        vec3(1.0),
        clamp(naturalDensity3, vec3(0.32), vec3(1.0)),
        troughEffect);

    const vec3 rawExcess = max(naturalDensity3 - vec3(1.0), vec3(0.0));
    // No positive focusing contribution: skip tint lookup, pow and exp.
    if(all(lessThanEqual(naturalDensity3, vec3(1.0)))) return troughMod;
    const float focusSweetSpot =
        smoothstep(0.25, 0.90, waterDepth) * (1.0 - smoothstep(3.5, 9.5, waterDepth));
    const float focusGamma = mix(1.05, 1.28, focusSweetSpot);
    const vec3 shapedExcess = pow(rawExcess, vec3(focusGamma));
    const float kCausticPeakCap = 4.2;
    const vec3 compressedExcess =
        kCausticPeakCap * (vec3(1.0) - exp(-shapedExcess / kCausticPeakCap));

    const vec3 localWaterTrans = exp(-waterAbsorptionColorAt(receiverWorldPos.xz) * 1.25);
    const float localTransLuma = max(dot(localWaterTrans, vec3(0.2126, 0.7152, 0.0722)), 0.05);
    const vec3 causticWaterTint = mix(
        vec3(1.0),
        clamp(localWaterTrans / localTransLuma, vec3(0.55), vec3(1.35)),
        0.32);

    const vec3 filamentBoost =
        compressedExcess * causticWaterTint * (WATER_CAUSTIC_STRENGTH * 0.92 * shallowRamp * distFade);

    return max(troughMod + filamentBoost, vec3(0.25));
#else
    // Keep the unsplit center sample as the brightness reference. Restrict
    // chroma to filament shoulders so troughs and bright cores stay neutral.
    const float center = naturalDensity3.g;
    const float shoulder = smoothstep(1.0, 1.28, center) *
        (1.0 - smoothstep(1.65, 2.65, center));
    const vec3 chroma = naturalDensity3 -
        vec3(dot(naturalDensity3, vec3(0.2126, 0.7152, 0.0722)));
    naturalDensity3 = vec3(center) + clamp(chroma * 1.45, vec3(-0.48), vec3(0.48))
        * (shoulder * smoothstep(0.0, 0.18, dispersion));

    const float distFade = 1.0 - smoothstep(maxDist * 0.72, maxDist, safeRayDistance);
    const float shallowRamp = smoothstep(0.06, 0.45, waterDepth);
    const float troughEffect = clamp(WATER_CAUSTIC_STRENGTH, 0.0, 1.35) * 0.46 * shallowRamp * distFade;
    const vec3 troughMod = mix(
        vec3(1.0),
        clamp(naturalDensity3, vec3(0.25), vec3(1.0)),
        troughEffect);

    const vec3 rawExcess = max(naturalDensity3 - vec3(1.0), vec3(0.0));
    // No positive focusing contribution: skip tint lookup, pow and exp.
    if(all(lessThanEqual(naturalDensity3,vec3(1.0)))) return troughMod;
    const float focusSweetSpot =
        smoothstep(0.35, 1.2, waterDepth) * (1.0 - smoothstep(4.5, 10.0, waterDepth));
    const float focusGamma = mix(1.15, 1.38, focusSweetSpot);
    const vec3 shapedExcess = pow(rawExcess, vec3(focusGamma));
    const float kCausticPeakCap = 3.2;
    const vec3 compressedExcess =
        kCausticPeakCap * (vec3(1.0) - exp(-shapedExcess / kCausticPeakCap));

    const vec3 localWaterTrans = exp(-waterAbsorptionColorAt(receiverWorldPos.xz) * 1.25);
    const float localTransLuma = max(dot(localWaterTrans, vec3(0.2126, 0.7152, 0.0722)), 0.05);
    const vec3 causticWaterTint = mix(
        vec3(1.0),
        clamp(localWaterTrans / localTransLuma, vec3(0.55), vec3(1.35)),
        0.32);

    const vec3 filamentBoost =
        compressedExcess * causticWaterTint * (WATER_CAUSTIC_STRENGTH * 1.15 * shallowRamp * distFade);

    return max(troughMod + filamentBoost, vec3(0.20));
#endif
}
