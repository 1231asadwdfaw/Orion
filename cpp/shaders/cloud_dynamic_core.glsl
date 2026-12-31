// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef CLOUD_DYNAMIC_CORE_GLSL
#define CLOUD_DYNAMIC_CORE_GLSL

// 2026-12-14 Perf Round 2: 100% lossless DYNAMIC density fast-path (clear-sky profile guard,
// exact pow(x,2/3) multiply, high-freq cellsTex upper-bound early-out). Set 0 to roll back.
#ifndef DYNAMIC_DENSITY_LOSSLESS_OPT
#define DYNAMIC_DENSITY_LOSSLESS_OPT 1
#endif

// dynamic sky Volumetric Cloud Core (2026-12-07).
// Parity with Volumetric_Clouds_Conservative_Density + Volumetric_Clouds_Extinction
// + Cloud_Profile (packed in FormationVolume.A slices 16/64/112).
// ZERO local arrays (`funcArr=0`).

bool dynamicCloudModeActive()
{
    return cam.skyModelParams.x > 0.5;
}

#ifdef DYNAMIC_PROFILE_2D_LUT
vec3 dynamicSampleCloudProfile(sampler3D formationTex, float u, float v)
{
    float uc = clamp(u, 0.0, 1.0) * (255.0 / 256.0) + (0.5 / 256.0);
    float vc = clamp(v, 0.0, 1.0) * (255.0 / 256.0) + (0.5 / 256.0);
    return textureLod(dynamicProfile2dTex, vec2(uc, vc), 0.0).rgb;
}
#else
vec3 dynamicSampleCloudProfile(sampler3D formationTex, float u, float v)
{
    float uc = clamp(u, 0.0, 1.0) * (255.0 / 256.0) + (0.5 / 256.0);
    float vc = clamp(v, 0.0, 1.0) * (255.0 / 256.0) + (0.5 / 256.0);
    float r = textureLod(formationTex, vec3(uc, vc, 16.5 / 128.0), 0.0).a;
    float g = textureLod(formationTex, vec3(uc, vc, 64.5 / 128.0), 0.0).a;
    float b = textureLod(formationTex, vec3(uc, vc, 112.5 / 128.0), 0.0).a;
    return vec3(r, g, b);
}
#endif

// DYNAMIC Volumetric_Clouds Floor Variation Color: darkens thick cumulus undersides
float dynamicFloorColorDarken(float h01, float cov, float floorColorStrength)
{
#if DYNAMIC_DENSITY_LOSSLESS_OPT
    float hNorm = clamp(h01 / 0.36, 0.0, 1.0);
    float baseDark = clamp(hNorm * hNorm, 0.32, 1.0);
#else
    float baseDark = clamp(pow(clamp(h01 / 0.36, 0.0, 1.0), 2.0), 0.32, 1.0);
#endif
    float strength = clamp(0.64 * clamp(floorColorStrength, 0.0, 1.5), 0.0, 0.92);
    return mix(1.0, baseDark, strength * smoothstep(0.35, 0.85, cov));
}

// dynamic sky per-time-of-day dynamic cloud lighting state
// (Day / Dawn-Dusk Golden Hour / Post-Sunset Silhouette Gap / Moonlit Night)
struct DynamicTodLighting
{
    float dayW;
    float goldenW;
    float twilightSilW;
    float nightW;
    float eveningW;
    float phaseGOffset;
    float phaseBlend;
    float msStrengthMul;
    float msOccMul;
    float skyAtmoBoost;
    float innerEmitLimit;
    vec3 directTint;
    vec3 skyTint;
    vec3 albedoTint;
    vec3 sunScatterScale;
    vec3 moonScatterScale;
};

DynamicTodLighting dynamicEvalTodLighting(
    float sunElev,
    float eveningW,
    float rain,
    float coverage,
    float sunsetWarmth,
    float stormBuild)
{
    DynamicTodLighting t;
    float clearW = 1.0 - rain * 0.65;
    float cov3 = clamp(coverage * 3.0, 0.0, 3.0);
    t.eveningW = clamp(eveningW, 0.0, 1.0);
    t.dayW = smoothstep(0.14, 0.42, sunElev);
    t.goldenW = smoothstep(-0.015, 0.045, sunElev) * (1.0 - smoothstep(0.12, 0.28, sunElev)) * clearW;
    // §21.4 boundary: preserve exact post-sunset silhouette bell window (never widen into moonlit night)
    t.twilightSilW = smoothstep(0.055, -0.015, sunElev) * (1.0 - smoothstep(-0.065, -0.120, sunElev)) * (1.0 - rain * 0.55);
    t.nightW = smoothstep(-0.075, -0.150, sunElev);

    // Cloud lighting equations:
    // - Volumetric Cloud Phase Blend: [1.7, 2.1] -> [0.65, 0.90]
    // - Current Volumetric Cloud Multiscattering Intensity: [1.3, 1.8] -> [1.0, 0.85]
    // - Current Volumetric Cloud Multiscattering Occlusion: abs(SunZ) [0.10, 0.30] -> [0.80, mix(1.0, 0.75, cov3)]
    // - Current Volumetric Multiscattering Phase 1: night * 0.80
    // - Current Volumetric Cloud Sky Atmo Contribution: +0.25 at cov3 [1.5, 2.0] & abs(SunZ) [0.025, 0.20]
    // - Current Volumetric Cloud Inner Emit Limit: cov3 [1.6, 2.1] -> [0.20, 0.08]
    t.phaseGOffset = (0.08 * t.goldenW - 0.03 * t.dayW - 0.14 * t.nightW);
    t.phaseBlend = mix(0.65, 0.90, smoothstep(1.70, 2.10, cov3));
    t.msStrengthMul = (1.0 - 0.08 * t.goldenW - 0.04 * t.dayW + 0.25 * t.nightW)
                    * mix(1.0, 0.85, smoothstep(1.30, 1.80, cov3));
    float occCov = mix(1.0, 0.75, smoothstep(1.30, 1.85, cov3));
    float occEl = mix(0.80, occCov, smoothstep(0.10, 0.30, abs(sunElev)));
    t.msOccMul = (1.0 + 0.18 * t.goldenW + 0.08 * t.dayW) * occEl;
    t.skyAtmoBoost = 1.0 + 0.25 * smoothstep(1.50, 2.00, cov3) * smoothstep(0.025, 0.20, abs(sunElev));
    t.innerEmitLimit = mix(0.20, 0.08, smoothstep(1.60, 2.10, cov3));

    // Normalized DYNAMIC DirectionalLight.CloudScatteredLuminanceScale (Sun=2.695/2.963/3.5, Moon=2.188/2.458/3.0)
    t.sunScatterScale = mix(vec3(1.0), vec3(0.8946, 0.9836, 1.1618), t.dayW * (1.0 - rain * 0.45));
    t.moonScatterScale = vec3(0.8690, 0.9765, 1.1917);

    // Dynamic Direct Sunlight / Moonlight Cloud Tint (Cloud Light Color Day / Dawn-Dusk / Night)
    float warmthAmt = clamp(sunsetWarmth, 0.0, 1.5);
    vec3 goldenDirect = mix(vec3(1.16, 0.94, 0.84), vec3(1.24, 0.86, 0.68), t.eveningW);
    vec3 dayDirect = vec3(1.00, 1.00, 1.01);
    vec3 nightDirect = vec3(0.92, 0.97, 1.08);
    vec3 dTint = mix(vec3(1.0), dayDirect, t.dayW);
    dTint = mix(dTint, mix(vec3(1.0), goldenDirect, clamp(warmthAmt, 0.0, 1.25)), t.goldenW);
    dTint = mix(dTint, nightDirect, t.nightW);
    t.directTint = dTint;

    // Dynamic Shadow-Side Sky Ambient Tint (Cloud Dark Color Day / Dawn-Dusk / Night)
    vec3 daySky = vec3(0.94, 0.99, 1.07);
    vec3 goldenSky = mix(vec3(0.76, 0.82, 1.12), vec3(0.68, 0.66, 1.08), t.eveningW);
    vec3 nightSky = vec3(0.88, 0.94, 1.10);
    vec3 sTint = mix(vec3(1.0), daySky, t.dayW * clearW);
    sTint = mix(sTint, goldenSky, t.goldenW * clamp(0.45 + 0.55 * warmthAmt, 0.0, 1.2));
    sTint = mix(sTint, nightSky, t.nightW * (1.0 - rain * 0.45));
    t.skyTint = sTint;

    // Dynamic Cloud Albedo (Current Volumetric Cloud Albedo: warm sunset (1.2,1.08,0.87) + storm damp)
    vec3 alb = vec3(1.0);
    float sunsetWarmW = smoothstep(0.20, 0.0, abs(sunElev + 0.03)) * clearW;
    alb = mix(alb, vec3(1.10, 1.04, 0.94), max(t.goldenW, sunsetWarmW * 0.65));
    alb = mix(alb, vec3(0.92, 0.95, 1.02), t.nightW);
    alb *= mix(vec3(1.0), vec3(0.84, 0.86, 0.90), clamp(stormBuild * 0.55, 0.0, 0.70));
    t.albedoTint = alb;
    return t;
}

// Biome-driven ground bounce albedo (from waterBiomeTint; subtle 38% tint so terrain color softly reflects on cloud bases)
vec3 dynamicEvalBiomeGroundAlbedo(vec4 waterBiomeTint)
{
    const vec3 neutral = vec3(0.30, 0.32, 0.28);
    if(waterBiomeTint.w <= 0.5)
    {
        return neutral;
    }
    vec3 bt = clamp(waterBiomeTint.rgb, vec3(0.08), vec3(0.95));
    float luma = max(dot(bt, vec3(0.2126, 0.7152, 0.0722)), 0.05);
    vec3 normed = clamp(bt * (0.30 / luma), vec3(0.12), vec3(0.65));
    return mix(neutral, normed, 0.38);
}

// UE5 Volumetric_Clouds Top/Bottom Emissive Color (Inner/Outer Emit Limit + pow(1-Ext,3) + Overcast Night Floor)
vec3 dynamicEvalEmissive(
    float density,
    float h01,
    float distFrac,
    DynamicTodLighting tod,
    vec3 skyZenithColor,
    vec3 skyHorizColor,
    float stormBuild,
    float coverage,
    float sunsetWarmth)
{
    float extProxy = density * 14.0;
    float emitLimit = mix(tod.innerEmitLimit, 0.06, clamp(distFrac, 0.0, 1.0));
    float extClamped = min(extProxy, emitLimit);
    float emitDensityGate = clamp(extClamped / max(tod.innerEmitLimit, 0.04), 0.0, 1.0);
    float overcastFrac = smoothstep(0.45, 0.90, coverage);
    float emitGate = mix(emitDensityGate, max(emitDensityGate, 0.30 * overcastFrac), tod.nightW);
#if DYNAMIC_DENSITY_LOSSLESS_OPT
    float thinEdgeBase = clamp(1.0 - clamp(extProxy * 0.72, 0.0, 1.0), 0.0, 1.0);
    float thinEdgeAlpha = thinEdgeBase * thinEdgeBase * thinEdgeBase;
#else
    float thinEdgeAlpha = pow(clamp(1.0 - clamp(extProxy * 0.72, 0.0, 1.0), 0.0, 1.0), 3.0);
#endif
    float hEmit = mix(pow(clamp(h01, 0.0, 1.0), 1.6), thinEdgeAlpha, 0.35);

    float overcastNightBoost = 1.0 + 1.25 * overcastFrac;
    float warmthScale = clamp(sunsetWarmth, 0.0, 1.5);
    vec3 goldenBot = mix(vec3(0.032, 0.015, 0.010), vec3(0.048, 0.016, 0.007), tod.eveningW) * (tod.goldenW * warmthScale);
    vec3 nightBot = vec3(0.0020, 0.0030, 0.0064) * (overcastNightBoost * tod.nightW);
    vec3 botEmit = skyHorizColor * (0.008 * tod.dayW) + goldenBot + nightBot;

    vec3 topEmit = skyZenithColor * mix(0.016, 0.022, max(tod.goldenW, tod.nightW))
        + vec3(0.006, 0.005, 0.016) * tod.goldenW
        + vec3(0.0016, 0.0026, 0.0058) * (overcastNightBoost * tod.nightW);

    return mix(botEmit, topEmit, hEmit) * emitGate
        * (1.0 - 0.45 * clamp(stormBuild, 0.0, 1.0) * (1.0 - tod.nightW * 0.65))
        * (1.0 - 0.88 * tod.twilightSilW);
}

// Carve distant lobes with the existing formation sample. The bias centers
// the correction on the volume means (R 0.26664, G 0.26436).
float dynamicFormationShape(vec2 formRG, float distToCam)
{
    float farWeight = smoothstep(12000.0, 30000.0, distToCam);
    float relief = dot(formRG, vec2(0.15, -0.35)) + 0.05253;
    return formRG.x + farWeight * relief;
}

// Fade to the existing zero-octave value before the last texture fetch stops.
// The second octave is already gone throughout this transition.
float dynamicFadeLastOctave(float hf, float distToCam)
{
    return mix(hf, 0.5, smoothstep(7400.0, 3200.0 / 0.3, distToCam));
}

float dynamicSampleDensity(
    vec3 posAlt,
    vec3 camAlt,
    float detailMip,
    bool simpleMode,
    NcCloudParams p,
    sampler2D cloudMapTex,
    sampler3D formationTex,
    sampler3D cellsTex,
    out float outH01
#ifdef NC_MARCH_WEATHER_REUSE
    , out float weatherSkip
#endif
    )
{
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

    // Continuous DYNAMIC macro density (Weather_Large_Variation + neural weather field)
    vec2 macroUv = pXZ / (NC_WEATHER_TILE * p.weatherScale) + 0.5;
    vec4 cmap = textureLod(cloudMapTex, macroUv, 0.0);
#ifdef NC_MARCH_WEATHER_REUSE
    weatherSkip = cmap.a;
#endif
    float baseCloudDensity = mix(0.22, 2.85, clamp(p.coverage, 0.05, 0.96));
    float macroVar = (cmap.r - 0.5) * 1.25;
    float finalDensity = clamp(baseCloudDensity + macroVar * (0.18 + 0.82 * p.clusterBreakup), 0.10, 3.40);
    // 2D Overcast Turbulence (CloudsTurbulence packed in cmap.b)
    float overcastTurb = (cmap.b - 0.5) * smoothstep(1.50, 2.50, finalDensity);
    finalDensity = clamp(finalDensity + overcastTurb * 0.45, 0.10, 3.40);

    float distToCam = length(posAlt - camAlt);
#ifdef NC_MARCH_DENSITY_PRECOMPUTE
    float distFrac = clamp(distToCam / p.densityViewDistance, 0.0, 1.0);
#else
    float distFrac = clamp(distToCam / ncEffectiveViewDistance(p), 0.0, 1.0);
#endif
#ifdef NC_MARCH_ZERO_FADE
    // Preserve outH01 and the weather alpha used for empty-space stepping.
    // Shadow probes bypass the close fade. Use the same saturated endpoints.
    if(distFrac >= 0.98 || (!simpleMode && distToCam <= 45.0))
        return 0.0;
#endif
    // Select the vertical profile from local weather before distance trims coverage.
    float profileU = clamp(finalDensity / 3.0, 0.0, 1.0);
    float farCovTrim = smoothstep(0.32, 0.92, distFrac) * 0.40;
    // Keep gaps between overlapping low clouds at grazing angles. Leave the
    // local formation profile, nearby clouds and higher decks unchanged.
    float lowBrokenDeck = (1.0 - smoothstep(1000.0, 2000.0, p.bottomHeight))
                        * (1.0 - smoothstep(0.60, 0.85, p.coverage))
                        * (1.0 - max(p.rain, p.thunder));
    farCovTrim += 0.78 * lowBrokenDeck * smoothstep(4000.0, 15000.0, distToCam);
    finalDensity = clamp(finalDensity - farCovTrim, 0.08, 3.40);

    float hMain = clamp(outH01, 0.0, 1.0);
    float mainMask = (outH01 < 1.0) ? 1.0 : 0.0;

    // DYNAMIC FormationVolume (256x256x128) calibrated to MC cloud thickness
    float dynamicCloudsScale = 7600.0 / max(p.noiseScale, 0.22);
    float extMain = 0.0;
    float macroShape = 0.0;
#if DYNAMIC_DENSITY_LOSSLESS_OPT
    if(mainMask > 0.5)
    {
        vec2 cloudUV = pXZ / dynamicCloudsScale;
        float formZ = fract(0.35 + p.timeSec * 0.0018 * p.convectionSpeed - hMain * (0.20 * max(p.windShearMul, 0.45)));
        vec3 form = textureLod(formationTex, vec3(cloudUV, formZ), simpleMode ? 0.8 : clamp(detailMip * 0.30, 0.0, 1.2)).rgb;

        // DYNAMIC Density Threshold: exact cube instead of SFU pow(x, 3.0)
        float dtBase = max(1.0 - finalDensity / 6.5, 0.0);
        float densityThreshold = dtBase * dtBase * dtBase - 0.25;
        float formation = dynamicFormationShape(form.rg, distToCam);
        macroShape = clamp(formation - densityThreshold, 0.0, 1.0) / max(1.0 - densityThreshold, 0.05);

        // Since prof.r in [0,1], consR = clamp(macroShape - (1 - prof.r), 0, 1) <= macroShape.
        // Skip floorVar + Cloud_Profile texture lookup whenever macroShape <= 0.004.
        if(macroShape > 0.004)
        {
            float floorVarClear = 0.25 * p.baseErosion;
            float floorVarCloudy = 0.58 * p.baseErosion;
            float floorVar = clamp(
                mix(hMain, 1.0, -(form.b * form.b) * mix(floorVarClear, floorVarCloudy, clamp(finalDensity - 1.5, 0.0, 1.0))) + overcastTurb * 0.08,
                0.0, 1.0);
            vec3 prof = dynamicSampleCloudProfile(formationTex, profileU, 1.0 - floorVar);
            float consR = clamp(macroShape - (1.0 - prof.r), 0.0, 1.0);

            if(consR > 0.004)
            {
                float mainThick = p.thickness;
                float detailInv = 1.0 / max(p.detailScale, 0.35);
// 2026-12-27 Far-Cloud Quality Opt #3 (0.00ms, 0 extra taps): tighten distant
// cellsTex mip clamping (footprint-guarded against aliasing) and boost 0-tap
// mid-band relief transfer across all Dynamic/Yunjing paths in 6.5..24 km.
#ifndef CLOUD_FAR_DETAIL_RELIEF_OPT
#define CLOUD_FAR_DETAIL_RELIEF_OPT 1
#endif

                vec3 noiseScale3D = vec3(1100.0 * detailInv, max(880.0, mainThick * 0.62) * detailInv, 1100.0 * detailInv);
                vec3 noisePos = vec3(pXZ.x, hMain * mainThick, pXZ.y) / noiseScale3D;
#if CLOUD_FAR_DETAIL_RELIEF_OPT
                float cellsMip = simpleMode ? 0.6 : clamp(detailMip * 0.30, 0.0, 0.95);
#ifdef NC_MARCH_DENSITY_PRECOMPUTE
                if(!simpleMode)
                {
                    float texelFootprint = (p.rayFootprint * distToCam) / max(noiseScale3D.x * (1.0 / 128.0), 1.0);
#if ORION_CLOUD_V24
                    cellsMip = max(cellsMip, clamp(log2(max(texelFootprint, 1.0)) * (yjEnabled()?.65:.55), 0.0, yjEnabled()?1.72:1.25));
#else
                    cellsMip = max(cellsMip, clamp(log2(max(texelFootprint, 1.0)) * 0.55, 0.0, 1.25));
#endif
                }
#endif
#ifdef YJ_RIM_CAPTURE
                vec4 cell20 = textureLod(cellsTex, noisePos, cellsMip);
                vec3 mainSample = cell20.rgb;
                if (!simpleMode && cam.ueCloudA.x == 2.) {
                    float crown20 = smoothstep(.075,.42,hMain);
                    float edge20 = 1.-smoothstep(.04,.38,consR);
                    yjFold20 = clamp((.48*(cell20.a-.28)+.30*(mainSample.b-mainSample.g)+.32*edge20)
                                      *(.48+.52*crown20),-.21,.21);
                }
#else
                vec3 mainSample = textureLod(cellsTex, noisePos, cellsMip).rgb;
#endif
#else
                vec3 mainSample = textureLod(cellsTex, noisePos, simpleMode ? 0.6 : clamp(detailMip * 0.45, 0.0, 1.5)).rgb;
#endif

                float erosion3D = 1.15 * clamp(p.erosionStrength, 0.0, 2.0);
                float erosionPow = clamp(2.2 * p.profileCurve, 1.0, 4.5);
                float minErosion = max(prof.b, 0.14);
                float baseShape = consR - pow(max(mainSample.r, 0.0), erosionPow) * (erosion3D * minErosion);
#if ORION_CLOUD_V31
                if(yjEnabled()){
                    float mid30=clamp(.56*(form.b-form.g)+.44*(mainSample.b-mainSample.r),-.31,.31);
                    float far30=smoothstep(4900.,13100.,distToCam);
                    float edge30=smoothstep(.035,.22,baseShape)*(1.-smoothstep(.39,.79,baseShape));
                    baseShape+=.22*far30*edge30*mid30;
                }
#endif

#ifdef NC_MARCH_DENSITY_PRECOMPUTE
#if CLOUD_FAR_DETAIL_RELIEF_OPT
                // 0-tap relief transfer from retiring fine octaves into already-fetched
                // Cells/Formation bands (footprint-clamped to stay shimmer-free).
                if(!simpleMode && distToCam > 6500.0)
                {
                    float footprint = p.rayFootprint * distToCam;
                    float far = smoothstep(6500.0, 15000.0, distToCam);
                    float band = 1.0 - smoothstep(0.06, 0.24, footprint / noiseScale3D.x);
                    float relief = (mainSample.g - mainSample.r) * 0.58 + (form.g - form.r) * 0.42;
                    float gate = smoothstep(0.012, 0.18, consR) * (1.0 - smoothstep(0.32, 0.72, baseShape));
#if ORION_CLOUD_V24
                    baseShape += clamp(relief, -0.42, 0.42) * ((yjEnabled()?.28:.24)*p.detailContrast)*far*band*gate;
                    // Lift resolvable shoulders instead of sharpening single noise texels.
                    float middle24=clamp(.65*(form.b-form.g)+.35*(mainSample.b-mainSample.r),-.26,.26);
                    if(yjEnabled()) baseShape+=.118*middle24*far*gate*(.55+.45*band);
#else
                    baseShape += clamp(relief, -0.42, 0.42) * (0.24 * p.detailContrast) * far * band * gate;
#endif
                }
#else
                // Yunjing: smoothly transfer relief from the retiring fine
                // octave to the resolved Cells/Formation bands. No new taps.
                if(!simpleMode && yjEnabled()){
                    float footprint=p.rayFootprint*distToCam;
                    float far=smoothstep(7400.,15500.,distToCam);
                    float band=1.-smoothstep(.045,.15,footprint/noiseScale3D.x);
                    float relief=(mainSample.g-mainSample.r)*.55+(form.g-form.r)*.45;
                    float gate=smoothstep(.012,.19,consR)*(1.-smoothstep(.28,.65,baseShape));
                    baseShape+=clamp(relief,-.38,.38)*(.16*p.detailContrast)*far*band*gate;
                }
#endif
#endif
                // DYNAMIC High-Frequency Multi-Octave Custom HLSL Loop (smoothly faded over 10..20 km)
                // Upper bound: cellsTex.r <= 1.0 => (hf - 0.55) <= 0.67; skip both 3D fetches if detailedShape <= 0 is guaranteed.
                float detailedShape = baseShape;
                float hfFade = 1.0 - smoothstep(10000.0, 20000.0, distToCam);
                if(!simpleMode && hfFade > 0.01)
                {
                    float hfScale = 0.32 * p.detailContrast * mainSample.b * hfFade;
                    if(!(hfScale >= 0.0 && baseShape + 0.671 * hfScale <= 0.0))
                    {
                        float oct = min(3200.0 / max(distToCam, 120.0), 2.0);
                        vec3 hfUvw = noisePos * 3.5 + mainSample * (0.12 * p.turbulenceBoil);
                        float hf = 0.5;
#ifdef NC_MARCH_FIXED_OCTAVES
                        // For either accepted octave, oct > .3 implies clamp(oct*4,0,1) == 1.
                        // Keep the subtraction before the second test for float32 boundary parity.
                        if(oct > 0.3)
                        {
                            hf += textureLod(cellsTex, fract(hfUvw), 0.0).r - 0.55;
                            if(oct - 1.0 > 0.3)
                                hf += (textureLod(cellsTex, fract(hfUvw * 2.0), 0.0).r - 0.55) * 0.6;
                        }
#else
                        float strength = 1.0;
                        for(int o = 0; o < 2; ++o)
                        {
                            if(oct > 0.3)
                            {
                                hf += (textureLod(cellsTex, fract(hfUvw), 0.0).r - 0.55) * strength * clamp(oct * 4.0, 0.0, 1.0);
                                strength *= 0.6;
                                hfUvw *= 2.0;
                                oct -= 1.0;
                            }
                        }
#endif
                        hf = dynamicFadeLastOctave(hf, distToCam);
                        detailedShape = baseShape + (hf - 0.55) * hfScale;
                    }
                }
                if(detailedShape > 0.0)
                {
                    float extPow = clamp(2.15 * (p.sharpness / 0.75), 1.15, 3.60);
                    extMain = detailedShape * pow(max(prof.g, 0.0), extPow);
                }
            }
        }
    }
#else
    vec2 cloudUV = pXZ / dynamicCloudsScale;
    float formZ = fract(0.35 + p.timeSec * 0.0018 * p.convectionSpeed - hMain * (0.20 * max(p.windShearMul, 0.45)));
    vec3 form = textureLod(formationTex, vec3(cloudUV, formZ), simpleMode ? 0.8 : clamp(detailMip * 0.30, 0.0, 1.2)).rgb;

    // DYNAMIC Floor Variation Level + 2D Overcast floor turbulence
    float floorVarClear = 0.25 * p.baseErosion;
    float floorVarCloudy = 0.58 * p.baseErosion;
    float floorVar = clamp(
        mix(hMain, 1.0, -(form.b * form.b) * mix(floorVarClear, floorVarCloudy, clamp(finalDensity - 1.5, 0.0, 1.0))) + overcastTurb * 0.08,
        0.0, 1.0);

    // DYNAMIC Density Threshold & Cloud_Profile lookup
    float densityThreshold = pow(max(1.0 - finalDensity / 6.5, 0.0), 3.0) - 0.25;
    float formation = dynamicFormationShape(form.rg, distToCam);
    macroShape = clamp(formation - densityThreshold, 0.0, 1.0) / max(1.0 - densityThreshold, 0.05);
    vec3 prof = dynamicSampleCloudProfile(formationTex, profileU, 1.0 - floorVar);
    float consR = clamp(macroShape - (1.0 - prof.r), 0.0, 1.0) * mainMask;

    // DYNAMIC 3D Erosion (3DCells_128) + Minimum Erosion floor (only fetched inside non-empty macro shape)
    if(consR > 0.004)
    {
        float mainThick = p.thickness;
        float detailInv = 1.0 / max(p.detailScale, 0.35);
        vec3 noiseScale3D = vec3(1100.0 * detailInv, max(880.0, mainThick * 0.62) * detailInv, 1100.0 * detailInv);
        vec3 noisePos = vec3(pXZ.x, hMain * mainThick, pXZ.y) / noiseScale3D;
        vec3 mainSample = textureLod(cellsTex, noisePos, simpleMode ? 0.6 : clamp(detailMip * 0.45, 0.0, 1.5)).rgb;

        float erosion3D = 1.15 * clamp(p.erosionStrength, 0.0, 2.0);
        float erosionPow = clamp(2.2 * p.profileCurve, 1.0, 4.5);
        float minErosion = max(prof.b, 0.14);
        float baseShape = consR - pow(max(mainSample.r, 0.0), erosionPow) * (erosion3D * minErosion);

        // DYNAMIC High-Frequency Multi-Octave Custom HLSL Loop (smoothly faded over 10..20 km)
        float detailedShape = baseShape;
        float hfFade = 1.0 - smoothstep(10000.0, 20000.0, distToCam);
        if(!simpleMode && hfFade > 0.01)
        {
            float oct = min(3200.0 / max(distToCam, 120.0), 2.0);
            vec3 hfUvw = noisePos * 3.5 + mainSample * (0.12 * p.turbulenceBoil);
            float hf = 0.5;
            float strength = 1.0;
            for(int o = 0; o < 2; ++o)
            {
                if(oct > 0.3)
                {
                    hf += (textureLod(cellsTex, fract(hfUvw), 0.0).r - 0.55) * strength * clamp(oct * 4.0, 0.0, 1.0);
                    strength *= 0.6;
                    hfUvw *= 2.0;
                    oct -= 1.0;
                }
            }
            hf = dynamicFadeLastOctave(hf, distToCam);
            detailedShape = baseShape + (hf - 0.55) * (0.32 * p.detailContrast * mainSample.b * hfFade);
        }
        float extPow = clamp(2.15 * (p.sharpness / 0.75), 1.15, 3.60);
        extMain = max(detailedShape, 0.0) * pow(max(prof.g, 0.0), extPow);
    }
#endif

    float ext = extMain;

    // DYNAMIC Rain Virga / Precipitation Curtains hanging beneath thick rainy cloud bases
    if(p.virgaStrength > 0.01 && (p.rain > 0.12 || p.thunder > 0.12) && hMain < 0.28 && macroShape > 0.28)
    {
        float precipW = clamp(max(p.rain, p.thunder), 0.0, 1.0);
        vec2 virgaXZ = pXZ + windDir * ((0.28 - hMain) * p.thickness * 0.28);
        vec3 virgaUvw = vec3(virgaXZ / 950.0, hMain * 0.45);
        float streak = textureLod(cellsTex, virgaUvw, simpleMode ? 1.2 : clamp(detailMip * 0.5, 0.0, 1.5)).g;
        float heightEnv = smoothstep(0.28, 0.06, hMain) * smoothstep(0.0, 0.04, hMain);
        float covGate = smoothstep(0.28, 0.72, macroShape) * smoothstep(1.10, 2.10, finalDensity);
        ext += heightEnv * covGate * precipW * p.virgaStrength * smoothstep(0.25, 0.80, streak) * 0.042;
    }

    if(ext <= 1.0e-4)
    {
        return 0.0;
    }

    // DYNAMIC Close Fade (bypassed for shadow/MS-cache simpleMode probes) + Gentle Far Distance Fade
    float closeFade = simpleMode ? 1.0 : smoothstep(45.0, 260.0, distToCam);
    float df = 1.0 - smoothstep(0.48, 0.98, distFrac);
    float distFade = df * mix(0.60, 1.0, df) * closeFade;
    return ext * distFade * (ncResolveSigmaT(p, pXZ) * 6.5);
}

#endif
