// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef SKY_DYNAMIC_ATMO_COMMON_GLSL
#define SKY_DYNAMIC_ATMO_COMMON_GLSL

// =============================================================================
// sky_dynamic_atmo_common.glsl — Dynamic sky atmosphere
// medium & luminance formulas (pure compute LUTs only; NEVER include in RT).
// Requires sky_hillaire_lut.glsl to be included first.
// =============================================================================

float dynamicSunElevationFromPhase(float phase01)
{
    float angle = fract(phase01) * 6.28318530718;
    float s = sin(angle);
    return normalize(vec3(cos(angle), SOLAR_LATITUDE_COS * s, SOLAR_LATITUDE_SIN * s)).y;
}

float dynamicComputeOvercast01(float cloudCov, float rain, float thunder)
{
    float cov3 = cloudCov * 3.0;
    float covOvercast = clamp((cov3 - 1.20) / (2.10 - 1.20), 0.0, 1.0);
    return clamp(max(covOvercast, max(rain * 0.85, thunder * 0.95)), 0.0, 1.0);
}

vec3 dynamicRgbToHsv(vec3 c)
{
    vec4 K = vec4(0.0, -1.0 / 3.0, 2.0 / 3.0, -1.0);
    vec4 p = (c.g < c.b) ? vec4(c.bg, K.wz) : vec4(c.gb, K.xy);
    vec4 q = (c.r < p.x) ? vec4(p.xyw, c.r) : vec4(c.r, p.yzx);
    float d = q.x - min(q.w, q.y);
    float e = 1.0e-10;
    return vec3(abs(q.z + (q.w - q.y) / (6.0 * d + e)), d / (q.x + e), q.x);
}

vec3 dynamicHsvToRgb(vec3 hsv)
{
    vec4 K = vec4(1.0, 2.0 / 3.0, 1.0 / 3.0, 3.0);
    vec3 p = abs(fract(hsv.xxx + K.xyz) * 6.0 - K.www);
    return hsv.z * mix(K.xxx, clamp(p - K.xxx, 0.0, 1.0), hsv.y);
}

SkyAtmoParams dynamicBuildSkyAtmoExact(
    SkyAtmoParams baseAtmo,
    float sunEl,
    float cloudCov,
    float rain,
    float thunder,
    float udwDust)
{
    SkyAtmoParams a = baseAtmo;

    // Preserve user UBO multipliers relative to Hillaire base (1.0 == exact Dynamic)
    float rUserScale = baseAtmo.betaRayleigh.b / SKY_HIL_BASE_BETA_RAYLEIGH.b;
    float mUserScale = baseAtmo.betaMieScatter.b / SKY_HIL_BASE_BETA_MIE_SCATTER.b;
    float absRatio = max(baseAtmo.betaMieExtinct.b / max(baseAtmo.betaMieScatter.b, 1.0e-7) - 1.0, 0.0);
    float oUserScale = baseAtmo.betaOzone.g / SKY_HIL_BASE_BETA_OZONE.g;
    float gUserScale = clamp(baseAtmo.mieG / 0.80, 0.25, 1.25);

    // UE5 Night Filter: (1 - MapRangeClamped(ueSunZ, 0.036040, -0.063190, 0, 1))^2, where ueSunZ = -sunEl
    float dayRamp = clamp((sunEl + 0.036040) / (0.063190 + 0.036040), 0.0, 1.0);
    float nightFilter = (1.0 - dayRamp) * (1.0 - dayRamp);

    // UE5 3 Color Time Blend + Current Rayleigh Scattering Color
    float sunHeight = sunEl * 0.5 + 0.5;
    float dawnAlpha = clamp((0.65 - sunHeight) / (0.65 - 0.50), 0.0, 1.0);
    vec3 rColor = mix(
        mix(vec3(0.168627, 0.407843, 1.0), vec3(0.170000, 0.409234, 1.0), dawnAlpha),
        vec3(0.241211, 0.347328, 0.609375),
        nightFilter);

    float dynamicOvercast = dynamicComputeOvercast01(cloudCov, rain, thunder);
    float horizonDesat = mix(0.40, 0.70, clamp((0.20 - abs(sunEl)) / (0.20 - 0.03), 0.0, 1.0));
    float rayDesat = clamp(dynamicOvercast * horizonDesat, 0.0, 1.0);
    float rLuma = dot(rColor, vec3(0.2126, 0.7152, 0.0722));
    rColor = mix(rColor, vec3(rLuma), rayDesat);
    a.betaRayleigh = rColor * (0.040 * rUserScale);

    // UE5 Current Mie Anisotropy & Current Mie Scattering Scale
    float cov3 = cloudCov * 3.0;
    float mieAnisoAlpha = clamp(max(clamp((cov3 - 1.30) / (2.30 - 1.30), 0.0, 1.0), rain * 0.85), 0.0, 1.0);
    a.mieG = clamp(mix(0.75, 0.05, mieAnisoAlpha) * gUserScale, 0.04, 0.95);

    float mieCovAlpha = clamp((cov3 - 1.35) / (3.00 - 1.35), 0.0, 1.0);
    float mieScale = mix(0.003996, 0.020, mieCovAlpha * mieCovAlpha) + rain * 0.006 + udwDust * 0.012;
    const vec3 dynamicMieTint = vec3(0.802083, 0.879982, 1.0);
    a.betaMieScatter = dynamicMieTint * (mieScale * mUserScale);

    // Constant MieAbsorptionScale (does not scale 5x with overcast)
    vec3 betaMieAbs = vec3(0.003996 * absRatio * mUserScale);
    a.betaMieExtinct = a.betaMieScatter + betaMieAbs;

    // UE5 Current Sky Atmosphere Absorption Color (ueSunZ = -sunEl)
    float ueSunZ = -sunEl;
    float twAlpha = clamp((ueSunZ - (-0.025)) / (0.025 - (-0.025)), 0.0, 1.0);
    vec3 absSrcCol = mix(vec3(0.198069, 0.095307, 1.0), vec3(0.030354, 0.181178, 1.0), twAlpha);
    vec3 absHsv = dynamicRgbToHsv(absSrcCol);
    absHsv.x = fract(absHsv.x + 0.5);
    vec3 absCompRgb = dynamicHsvToRgb(absHsv);
    float ozoneOvercastMul = mix(1.0, 0.40, clamp((cov3 - 1.30) / (2.50 - 1.30), 0.0, 1.0));
    float absScale = mix(0.002, 0.004, twAlpha) * ozoneOvercastMul * oUserScale;
    a.betaOzone = absCompRgb * absScale;

    return a;
}

vec3 dynamicOvercastLuminanceFactor(float sunEl, float dynamicOvercast, float rain)
{
    float sunAlpha = clamp((abs(sunEl) - 0.07) / (0.20 - 0.07), 0.0, 1.0);
    vec3 ovTint = mix(
        vec3(0.526558, 0.547992, 0.578000),
        vec3(0.871367, 0.913099, 1.000000),
        sunAlpha);
    float ovBoost = mix(1.0, 1.25, dynamicOvercast * (1.0 - rain * 0.65));
    return mix(vec3(1.0), ovTint * ovBoost, dynamicOvercast);
}

#endif // SKY_DYNAMIC_ATMO_COMMON_GLSL
