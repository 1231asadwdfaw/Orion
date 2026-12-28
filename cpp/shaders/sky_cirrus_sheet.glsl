// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef SKY_CIRRUS_SHEET_GLSL
#define SKY_CIRRUS_SHEET_GLSL
#include "wind_common.glsl"

// 2026-12-27 Cirrus V2 Overhaul (photorealistic high-altitude ice-crystal clouds):
// - Quintic integer-hash noise + analytic divergence-free Curl jet-stream flow warping
//   (eliminates grid-aligned plastic streaks and distant trig jitter; ZERO local arrays)
// - Three naturally coexisting meteorological species with clean open-sky breathing room:
//     1) Cirrus fibratus / spissatus (sweeping rotated ridged feathered filaments)
//     2) Cirrus uncinus (curved "mares' tails" dense tufts + wind-sheared fallstreaks)
//     3) Localized Cirrocumulus (delicate high-altitude gravity-wave mackerel ripples)
// - Dual-layer micro-parallax (main ice deck + sheared lower fallstreak veil)
// - 2-tap sunward optical-depth self-shadowing (only evaluated on non-empty cirrus pixels)
// - Hexagonal ice-crystal multi-lobe phase function + thin-filament silver lining +
//   subtle 22-deg ice shimmer + high-altitude sunset warm-rim / cool-vault contrast
// Rollback: set SKY_CIRRUS_V2_OPT 0 to restore legacy 5-tap value-noise sheet.
#ifndef SKY_CIRRUS_V2_OPT
#define SKY_CIRRUS_V2_OPT 1
#endif
// 2026-12-27 Cirrus Polish:
// 1) Mid-scale cross-wind meander & softer filament aspect ratios break up ruler-straight horizon lines.
// 2) Spherical-night solar extinction prevents faint dark-red cirrus remnants over starry night skies.
// Rollback: set SKY_CIRRUS_POLISH_OPT 0.
#ifndef SKY_CIRRUS_POLISH_OPT
#define SKY_CIRRUS_POLISH_OPT 1
#endif

// Four lattice corners in parallel. Integer hashing avoids trigonometric
// precision loss in distant cells and requires no new sampler or descriptor.
float cirrusNoise(vec2 p)
{
    uvec2 i = uvec2(ivec2(floor(p)));
    uvec4 h = (i.x + uvec4(0,1,0,1)) * 0x9e3779b9u
            + (i.y + uvec4(0,0,1,1)) * 0x85ebca6bu;
    h ^= h >> 16u;
    h *= 0x7feb352du;
    h ^= h >> 15u;
    vec2 f = fract(p);
    f = f*f*(3.0-2.0*f);
    vec4 v = vec4(h) * (1.0 / 4294967296.0);
    return mix(mix(v.x,v.y,f.x), mix(v.z,v.w,f.x), f.y);
}

#if SKY_CIRRUS_V2_OPT

// Quintic C2-continuous value noise with exact analytic gradient: vec3(val, d/dx, d/dy).
// Zero finite-difference taps needed for divergence-free Curl jet-stream advection.
vec3 cirrusNoiseDeriv(vec2 p)
{
    uvec2 i = uvec2(ivec2(floor(p)));
    uvec4 h = (i.x + uvec4(0u, 1u, 0u, 1u)) * 0x9e3779b9u
            + (i.y + uvec4(0u, 0u, 1u, 1u)) * 0x85ebca6bu;
    h ^= h >> 16u;
    h *= 0x7feb352du;
    h ^= h >> 15u;
    vec4 v = vec4(h) * (1.0 / 4294967296.0);

    vec2 f = fract(p);
    vec2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    vec2 du = 30.0 * f * f * (f * (f - 2.0) + 1.0);

    float k0 = v.x;
    float k1 = v.y - v.x;
    float k2 = v.z - v.x;
    float k3 = v.x - v.y - v.z + v.w;

    float val = k0 + k1 * u.x + k2 * u.y + k3 * u.x * u.y;
    vec2 grad = du * vec2(k1 + k3 * u.y, k2 + k3 * u.x);
    return vec3(val, grad);
}

float cirrusQuintic(vec2 p)
{
    uvec2 i = uvec2(ivec2(floor(p)));
    uvec4 h = (i.x + uvec4(0u, 1u, 0u, 1u)) * 0x9e3779b9u
            + (i.y + uvec4(0u, 0u, 1u, 1u)) * 0x85ebca6bu;
    h ^= h >> 16u;
    h *= 0x7feb352du;
    h ^= h >> 15u;
    vec4 v = vec4(h) * (1.0 / 4294967296.0);
    vec2 f = fract(p);
    vec2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    return mix(mix(v.x, v.y, u.x), mix(v.z, v.w, u.x), u.y);
}

// Analytic divergence-free 2D curl displacement (organic curved jet-stream arcs)
vec2 cirrusCurl(vec2 p)
{
    vec3 d = cirrusNoiseDeriv(p);
    return vec2(d.z, -d.y);
}

// Transform world XZ into wind-aligned scaled cirrus coordinates.
vec2 cirrusWindCoords(vec2 xz, float timeSec, float scale, float stretch)
{
    vec2 w = windDirXZ();
    float drift = 19.0 * cam.highCloudParams1.z * windStrength() * clamp(cam.cloudShape2Params.w, 0.0, 3.0);
    vec2 q = vec2(dot(xz, w), dot(xz, vec2(-w.y, w.x)));
    q.x -= drift * timeSec;
    q /= max(scale, 0.25);
    q.x /= max(stretch, 0.25);
    return q;
}

// Fast macro field + multi-species cirrus density evaluation.
// Returns vec2(totalColumn, coreThickness01):
//   x = optical density column [0..~1.2]
//   y = dense-core / tuft ratio [0..1] (0 = gossamer translucent wisp, 1 = denser fibratus/uncinus spine)
vec2 cirrusEvaluateField(vec2 xz, float distanceM, float coverage, bool evalMicro)
{
    float timeSec = max(uintBitsToFloat(cam.padding), 0.0);
    float userScale = max(cam.highCloudParams1.x, 0.25);
    float userStretch = max(cam.highCloudParams1.y, 0.25);
    vec2 q = cirrusWindCoords(xz, timeSec, userScale, userStretch);

    // Keep fine ice filaments crisp even when the user cranks cirrusScale up (e.g., 3.35)
    // by decoupling micro-filament scale via sqrt(userScale).
    float detailScaleBoost = sqrt(userScale);

    // 1) Synoptic jet-stream macro corridor with divergence-free curl sweep (broad clean blue-sky gaps)
    vec2 macroWarp = cirrusCurl(q * vec2(1.0 / 26000.0, 1.0 / 18000.0) + vec2(4.3, 11.7));
    vec2 qMacro = q + macroWarp * vec2(6200.0, 4800.0);

    float synA = cirrusQuintic(qMacro * vec2(1.0 / 24000.0, 1.0 / 12500.0) + vec2(32.7, 14.1));
    float synB = cirrusQuintic(qMacro * vec2(1.0 / 11500.0, 1.0 / 6200.0) + vec2(71.3, -19.4));
    float synoptic = synA * 0.66 + synB * 0.34;

    float covBias = 0.24 * (coverage - 0.5) + 0.48 * cam.highCloudParams0.z;
    float macroEnv = smoothstep(0.41, 0.78, synoptic + covBias);
    if(macroEnv <= 0.002)
    {
        return vec2(0.0);
    }

    // Distance-based anti-aliasing fade for fine cross-wind frequencies
    float fineKeep = 1.0 - smoothstep(28000.0, 95000.0, distanceM);
    float midKeep  = 1.0 - smoothstep(65000.0, 185000.0, distanceM);

    // 2) Mesoscale shear flow warping (gives organic feather curves & hooked tails)
    vec2 shearCurl = cirrusCurl(qMacro * vec2(1.0 / 9200.0, 1.0 / 5400.0) + vec2(9.1, 23.5));
    vec2 qFlow = q + macroWarp * vec2(3200.0, 2600.0) + shearCurl * vec2(1850.0, 1450.0);

    // Rotate filament axes slightly off pure wind vector so bands fan and fork organically
    const mat2 rotA = mat2( 0.9659,  0.2588, -0.2588,  0.9659); // +15 deg
    const mat2 rotB = mat2( 0.9781, -0.2079,  0.2079,  0.9781); // -12 deg

    // --- Species A: Cirrus fibratus / spissatus (feathered jet-stream filaments) ---
    vec2 qFib1 = (rotA * qFlow) * detailScaleBoost;
    vec2 qFib2 = (rotB * (qFlow + shearCurl * 650.0)) * detailScaleBoost;
#if SKY_CIRRUS_POLISH_OPT
    // Mid-scale cross-wind meander breaks up ruler-straight perspective lines at low elevation
    float meander1 = cirrusQuintic(qFlow * vec2(1.0 / 5400.0, 1.0 / 3800.0) + vec2(-14.6, 29.3)) - 0.5;
    float meander2 = cirrusQuintic(qFlow * vec2(1.0 / 3900.0, 1.0 / 2900.0) + vec2(37.1, -18.4)) - 0.5;
    qFib1.y += meander1 * 920.0 * detailScaleBoost;
    qFib2.y += meander2 * 680.0 * detailScaleBoost;

    float spineN = cirrusQuintic(qFlow * vec2(1.0 / 7200.0, 1.0 / 1650.0) + vec2(3.4, 8.9));
    // Ridged filament extraction with slightly softer aspect ratio for organic horizon sweeps
    float rawStrand1 = cirrusQuintic(qFib1 * vec2(1.0 / 3600.0, 1.0 / 560.0) + vec2(17.4, 5.2));
    float ridge1 = 1.0 - abs(rawStrand1 * 2.0 - 1.0);
    ridge1 = ridge1 * ridge1;

    float rawStrand2 = cirrusQuintic(qFib2 * vec2(1.0 / 2500.0, 1.0 / 310.0) + vec2(43.8, -12.6));
    float ridge2 = 1.0 - abs(rawStrand2 * 2.0 - 1.0);
    ridge2 = mix(0.45, ridge2 * ridge2, midKeep);
#else
    float spineN = cirrusQuintic(qFlow * vec2(1.0 / 7200.0, 1.0 / 1650.0) + vec2(3.4, 8.9));
    // Ridged filament extraction: sharp feathery ridges with gossamer falloff
    float rawStrand1 = cirrusQuintic(qFib1 * vec2(1.0 / 4800.0, 1.0 / 520.0) + vec2(17.4, 5.2));
    float ridge1 = 1.0 - abs(rawStrand1 * 2.0 - 1.0);
    ridge1 = ridge1 * ridge1;

    float rawStrand2 = cirrusQuintic(qFib2 * vec2(1.0 / 3100.0, 1.0 / 280.0) + vec2(43.8, -12.6));
    float ridge2 = 1.0 - abs(rawStrand2 * 2.0 - 1.0);
    ridge2 = mix(0.45, ridge2 * ridge2, midKeep);
#endif

    float microWisp = 0.5;
    if(evalMicro && fineKeep > 0.01)
    {
        float rawMicro = cirrusQuintic(qFib1 * vec2(1.0 / 1850.0, 1.0 / 125.0) + vec2(71.2, 31.7) + vec2(spineN * 0.9, -rawStrand1 * 1.4));
        float rMicro = 1.0 - abs(rawMicro * 2.0 - 1.0);
        microWisp = mix(0.5, rMicro, fineKeep);
    }

    float fibratusShape = spineN * 0.42 + ridge1 * 0.34 + ridge2 * 0.16 + microWisp * 0.08;
    float fibratus = macroEnv * smoothstep(0.31, 0.80, fibratusShape);
    // Gossamer veil halo around thicker fibratus bands
    float veilHalo = macroEnv * smoothstep(0.24, 0.68, spineN * 0.65 + rawStrand1 * 0.35) * 0.24;

    // --- Species B: Cirrus uncinus ("mares' tails" — denser curved tufts + trailing wisps) ---
    vec2 qUnc = qFlow * detailScaleBoost;
    float uncRegime = smoothstep(0.42, 0.76, cirrusQuintic(qMacro * vec2(1.0 / 19000.0, 1.0 / 15000.0) + vec2(-21.3, 47.8)));
    float uncTuft = 0.0;
    float uncTail = 0.0;
    if(uncRegime > 0.01)
    {
        float tuftN = cirrusQuintic(qUnc * vec2(1.0 / 3400.0, 1.0 / 1900.0) + vec2(55.1, -33.2));
        uncTuft = smoothstep(0.54, 0.84, tuftN) * uncRegime * macroEnv;
        // Shift downwind and curve cross-wind to draw the falling ice-crystal hook tail
        vec2 tailCoord = qUnc + vec2(1750.0, shearCurl.y * 900.0 + 420.0 * (tuftN - 0.5));
        float tailHead = smoothstep(0.46, 0.80, cirrusQuintic(tailCoord * vec2(1.0 / 4200.0, 1.0 / 1500.0) + vec2(55.1, -33.2)));
        float tailFib = mix(0.5, 1.0 - abs(cirrusQuintic(tailCoord * vec2(1.0 / 2600.0, 1.0 / 240.0) + vec2(12.7, 81.4)) * 2.0 - 1.0), midKeep);
        uncTail = tailHead * smoothstep(0.22, 0.78, tailFib) * uncRegime * macroEnv * 0.68;
    }

    // --- Species C: Localized Cirrocumulus (delicate gravity-wave mackerel ripples) ---
    float ccRipples = 0.0;
    if(evalMicro && midKeep > 0.02)
    {
        float ccZone = smoothstep(0.60, 0.84, cirrusQuintic(qMacro * vec2(1.0 / 21000.0, 1.0 / 17000.0) + vec2(88.4, -64.1)));
        if(ccZone > 0.01)
        {
            vec2 qCc = (rotB * qFlow) * detailScaleBoost;
            float waveStrip = 0.5 + 0.5 * sin(qCc.y * (6.2831853 / 920.0) + (spineN - 0.5) * 3.2);
            float cellPuff = cirrusQuintic(qCc * vec2(1.0 / 780.0, 1.0 / 540.0) + vec2(19.2, 62.8));
            float ripple = smoothstep(0.32, 0.82, cellPuff * mix(0.45, 1.15, waveStrip));
            ccRipples = macroEnv * ccZone * ripple * midKeep * 0.55;
        }
    }

    float totalCol = max(fibratus + veilHalo, max(uncTuft * 0.95 + uncTail, ccRipples));
    // Soft organic feathering at edges (preserves delicate wisps without chalky hard cutoffs)
    totalCol = clamp(totalCol, 0.0, 1.35);
    float coreRatio = clamp(
        (fibratus * 0.72 + uncTuft * 1.10 + ccRipples * 0.85) / max(totalCol + 0.08, 0.08),
        0.0, 1.0);
    return vec2(totalCol, coreRatio);
}

float cirrusColumn(vec2 xz, float distanceM, float coverage)
{
    return cirrusEvaluateField(xz, distanceM, coverage, true).x;
}

float cirrusHG(float mu, float g)
{
    float g2 = g * g;
    float d = max(1.0 + g2 - 2.0 * g * mu, 1.0e-4);
    return 0.07957747155 * (1.0 - g2) / (d * sqrt(d));
}

// Solve distance along ray to spherical shell at altitude `height`.
float cirrusShellDistance(float originY, float rayY, float height, float radius)
{
    float gap = height - originY;
    if(gap <= 0.0) return -1.0;
    float b = (radius + originY) * rayY;
    float c = gap * (2.0 * radius + height + originY);
    return c / (sqrt(b * b + c) + b);
}

// A dual-layer ice-crystal sheet draped over the planet with 2-tap sunward relief.
vec3 compositeCirrus(vec3 background, vec3 origin, vec3 ray, vec3 sun, vec3 moon,
                     float solarIrradiance, vec3 skyRay)
{
    if(ray.y <= 0.004 || cam.highCloudParams0.x < 0.5 || cam.highCloudParams0.w <= 0.0 || abs(cam.weatherParams.z - 1.0) >= 0.25)
        return background;

    float height = max(cam.highCloudParams0.y, cam.cloudParams0.x + cam.cloudParams0.y + 3200.0);
    float radius = SKY_HIL_BOTTOM_KM * 1000.0;
    float t = cirrusShellDistance(origin.y, ray.y, height, radius);
    if(t <= 0.0) return background;

    // Graceful perspective extension to the distant horizon (replaces abrupt 90km cutoff)
    float fade = smoothstep(0.008, 0.085, ray.y) * (1.0 - smoothstep(140000.0, 285000.0, t));
    if(fade <= 0.0001) return background;

    float cov = clamp(cam.cloudParams0.z, 0.0, 1.0);
    vec2 xzMain = (origin.xz - cam.cloudParams3.xy) + t * ray.xz;
    vec2 mainSample = cirrusEvaluateField(xzMain, t, cov, true);

    // Subtle secondary lower fallstreak layer (-720 m altitude, wind-sheared) for genuine
    // 3D aerial parallax instead of a flat single 2D wallpaper plane.
    float col = mainSample.x;
    float coreRatio = mainSample.y;
    float lowerHeight = height - 720.0;
    if(lowerHeight > origin.y + 200.0 && t < 165000.0)
    {
        float tLow = cirrusShellDistance(origin.y, ray.y, lowerHeight, radius);
        if(tLow > 0.0)
        {
            vec2 windShear = windDirXZ() * (340.0 * clamp(cam.highCloudParams1.y, 0.4, 2.5));
            vec2 xzLow = (origin.xz - cam.cloudParams3.xy) + tLow * ray.xz + windShear;
            vec2 lowSample = cirrusEvaluateField(xzLow, tLow, cov, false);
            float lowWeight = 0.34 * (1.0 - smoothstep(75000.0, 165000.0, t));
            col = max(col, col * 0.88 + lowSample.x * lowWeight);
            coreRatio = mix(coreRatio, min(coreRatio, lowSample.y * 0.75), clamp(lowSample.x * lowWeight, 0.0, 0.45));
        }
    }

    if(col <= 0.0015) return background;

    // Physical slanted optical thickness (restrained at grazing angles so horizon stays airy)
    float slantPath = 1.0 / max(ray.y, 0.24);
    float effDensity = cam.highCloudParams0.w;
    float opticalDepth = 0.46 * effDensity * col * mix(1.0, slantPath, 0.55);
    float opacity = fade * (1.0 - exp(-opticalDepth));
    if(opacity < 0.0005) return background;

    // 2-tap sunward optical depth for crisp self-shadow relief (bright sunlit rims, sculpted cool undersides)
    vec2 sunHoriz = sun.xz;
    float sunHorizLen = length(sunHoriz);
    vec2 sunDir2 = (sunHorizLen > 1.0e-3) ? (sunHoriz / sunHorizLen) : vec2(1.0, 0.0);
    float sunSlantMul = clamp(1.0 / max(abs(sun.y) + 0.16, 0.18), 1.0, 4.2);
    float shScale = max(cam.highCloudParams1.x, 0.45);
    float shNear = cirrusEvaluateField(xzMain + sunDir2 * (520.0 * shScale * min(sunSlantMul, 2.2)), t, cov, false).x;
    float shFar  = cirrusEvaluateField(xzMain + sunDir2 * (1950.0 * shScale * min(sunSlantMul, 2.6)), t, cov, false).x;

    // Local self-shadow optical depth + crest highlight when cloud thins toward the sun
    float sunOd = effDensity * (col * 0.32 + shNear * 0.52 + shFar * 0.44) * mix(0.65, 1.35, coreRatio);
    float tSun = exp(-sunOd * 1.15);
    float msSun = exp(-sunOd * 0.32);
    float rimThin = exp(-col * effDensity * 1.65) * (1.0 - exp(-col * effDensity * 4.8));

    // Spherical planet altitude & local solar elevation at the 9..12 km cirrus deck
    // (catches direct stratospheric sunlight even when ground is already in post-sunset twilight!)
    vec3 n = normalize(vec3(0.0, radius + origin.y, 0.0) + t * ray);
    float rKm = SKY_HIL_BOTTOM_KM + height * 0.001;
    float localSunMu = dot(n, sun);
    vec3 sunT = skyHilTransmittanceToSun(skyTransmittanceTex, rKm, localSunMu);
    vec3 viewT = skyHilTransmittanceToTop(skyTransmittanceTex,
        SKY_HIL_BOTTOM_KM + max(origin.y, 0.0) * 0.001, ray.y)
        / max(skyHilTransmittanceToTop(skyTransmittanceTex, rKm, dot(n, ray)), vec3(0.0001));

    // Hexagonal ice-crystal multi-lobe scattering phase + subtle 22-deg prism shimmer
    float mu = clamp(dot(ray, sun), -1.0, 1.0);
    float theta = acos(mu);
    float pFwd  = cirrusHG(mu, 0.84);
    float pMid  = cirrusHG(mu, 0.34);
    float pBack = cirrusHG(mu, -0.22);
    float iceHalo22 = exp(-pow((theta - 0.384) / 0.068, 2.0)) * 0.032;

    // Forward silver-lining peaks in translucent thin wisps facing the sun
    float fwdMask = smoothstep(0.25, 0.96, mu);
    float silverTerm = (0.34 * pFwd + iceHalo22) * mix(0.45, 1.35, rimThin) * mix(0.55, 1.0, fwdMask);
    // Soften extreme forward glare right on the solar disk while preserving glowing ice filaments
    silverTerm /= (1.0 + 0.35 * max(silverTerm - 0.45, 0.0));

    // Direct single-scattering (crisp sculpted sunlit crests) + internal ice multi-scattering glow
#if SKY_CIRRUS_POLISH_OPT
    // Clean spherical-night solar extinction: prevents faint stratospheric red-only
    // transmittance residuals from leaving dirty dark-red streaks across starry night skies.
    float cirrusSunFade = smoothstep(-0.082, -0.018, localSunMu)
                        * smoothstep(-0.110, -0.042, sun.y);
    float sunTMax = max(sunT.r, max(sunT.g, sunT.b));
    float sunTLuma = dot(sunT, vec3(0.2126, 0.7152, 0.0722));
    vec3 cleanSunT = mix(sunT, vec3(sunTLuma), (1.0 - smoothstep(0.008, 0.055, sunTMax)) * 0.65)
                   * cirrusSunFade;
#else
    vec3 cleanSunT = sunT;
    float cirrusSunFade = 1.0;
#endif
    vec3 directSingle = cleanSunT * solarIrradiance * tSun * (0.046 + 0.54 * pMid + 0.24 * pBack + silverTerm);
    vec3 directMulti  = cleanSunT * solarIrradiance * msSun * (0.054 + 0.16 * pMid);

    // Subtle high-altitude sunset/sunrise warm-rim vs cool-indigo shadow contrast:
    // High-altitude sunlit ice glows rose-gold/peach while thick shaded spines absorb zenith blue.
    float sunsetWin = smoothstep(-0.08, 0.01, localSunMu) * (1.0 - smoothstep(0.07, 0.22, localSunMu)) * cirrusSunFade;
    vec3 sunsetRimTint = mix(vec3(1.0), vec3(1.10, 0.98, 0.92), sunsetWin * tSun * (1.0 - coreRatio * 0.5));
    vec3 direct = (directSingle + directMulti) * sunsetRimTint;

    // Two-source sky ambient: zenith blue-indigo + directional skyRay horizon bounce
    vec3 zenithSky = max(textureLod(skyScatteringTex, skyLutDirectionToUv(vec3(0.0, 1.0, 0.0)), 0.0).rgb, vec3(0.0));
    vec3 ambientSky = mix(zenithSky, max(skyRay, vec3(0.0)), 0.32);
    // Thick shaded cores receive slightly cooler zenith ambient for depth separation
    float ambOcc = mix(0.52, 0.78, 1.0 - coreRatio * 0.45);
    vec3 ambient = ambientSky * ambOcc * mix(vec3(1.0), vec3(0.86, 0.92, 1.12), sunsetWin * (1.0 - tSun) * 0.65);

    // Subtle moonlit high-altitude silver veil at night
    float moonPhase = skyModelMoonPhaseDim(cam.sssParams.z, 0.35);
    float moonMu = clamp(dot(ray, moon), -1.0, 1.0);
    float moonPhaseF = 0.55 + 0.45 * cirrusHG(moonMu, 0.65) * 4.0;
    vec3 lunar = skyModelMoonColor(-moon.y) * moonPhase
               * (0.016 * smoothstep(-0.02, 0.22, moon.y) * moonPhaseF * mix(0.65, 1.25, tSun));

    float rainDim = mix(1.0, 0.32, clamp(cam.weatherParams.x, 0.0, 1.0));
    vec3 source = (direct + lunar + ambient) * rainDim * cam.highCloudParams1.w;

    // Blend through physical atmospheric transmittance between camera and 9..12 km cirrus deck
    vec3 radiance = mix(skyRay, source, clamp(viewT, 0.0, 1.0));
    return mix(background, radiance, opacity);
}

#else

float cirrusColumn(vec2 xz, float distanceM, float coverage)
{
    vec2 w = windDirXZ();
    float drift = 19.0 * cam.highCloudParams1.z * windStrength() * clamp(cam.cloudShape2Params.w,0.0,3.0);
    vec2 q = vec2(dot(xz,w),dot(xz,vec2(-w.y,w.x)));
    q.x -= drift * max(uintBitsToFloat(cam.padding),0.0);

    q /= cam.highCloudParams1.x;
    q.x /= cam.highCloudParams1.y;

    // Independent synoptic patches, curved fallstreaks and fine filaments.
    float patchiness = cirrusNoise(q / vec2(16500.0,9200.0) + 32.7);
    float field = smoothstep(0.39,0.79,patchiness + 0.26*(coverage-0.5) + 0.50*cam.highCloudParams0.z);
    if(field < 0.002) return 0.0;
    float bend = cirrusNoise(q / vec2(7800.0,4700.0) + 9.1) - 0.5;
    q.y += 2300.0*bend;
    float band = cirrusNoise(q / vec2(6300.0,1150.0));
    q.y += 390.0*(band-0.5);
    float strands = cirrusNoise(q / vec2(3400.0,295.0) + 17.4);
    float fine = cirrusNoise(q / vec2(1650.0,92.0) + 71.2);
    // Fade unresolved cross-wind frequencies on grazing rays.
    fine = mix(fine,0.5,smoothstep(22000.0,58000.0,distanceM));
    strands = mix(strands,0.5,smoothstep(49000.0,105000.0,distanceM));
    float detail = dot(vec3(band,strands,fine),vec3(0.44,0.36,0.20));
    return field * smoothstep(0.34,0.83,detail);
}

// A 2D sheet draped over the planet. Solve the positive shell root in
// factored form so a near-vertical ray never subtracts two planet radii.
vec3 compositeCirrus(vec3 background, vec3 origin, vec3 ray, vec3 sun, vec3 moon,
                     float solarIrradiance, vec3 skyRay)
{
    if(ray.y <= 0.0 || cam.highCloudParams0.x < 0.5 || cam.highCloudParams0.w <= 0.0 || abs(cam.weatherParams.z-1.0) >= 0.25)
        return background;
    float height = max(cam.highCloudParams0.y,cam.cloudParams0.x+cam.cloudParams0.y+3200.0);
    float gap = height-origin.y;
    if(gap <= 0.0) return background;
    float radius = SKY_HIL_BOTTOM_KM*1000.0;
    float b = (radius+origin.y)*ray.y;
    float c = gap*(2.0*radius+height+origin.y);
    float t = c/(sqrt(b*b+c)+b);
    float fade = smoothstep(0.012,0.105,ray.y)*(1.0-smoothstep(90000.0,165000.0,t));
    if(fade <= 0.0) return background;
    vec2 xz = (origin.xz-cam.cloudParams3.xy)+t*ray.xz;
    float column = cirrusColumn(xz,t,clamp(cam.cloudParams0.z,0.0,1.0));
    float opacity = fade*(1.0-exp(-0.43*cam.highCloudParams0.w*column/max(ray.y,0.30)));
    if(opacity < 0.0001) return background;

    vec3 n = normalize(vec3(0.0,radius+origin.y,0.0)+t*ray);
    float r = SKY_HIL_BOTTOM_KM+height*0.001;
    vec3 sunT = skyHilTransmittanceToSun(skyTransmittanceTex,r,dot(n,sun));
    vec3 viewT = skyHilTransmittanceToTop(skyTransmittanceTex,
        SKY_HIL_BOTTOM_KM+max(origin.y,0.0)*0.001,ray.y)
        / max(skyHilTransmittanceToTop(skyTransmittanceTex,r,dot(n,ray)),vec3(0.0001));
    float mu = clamp(dot(ray,sun),-1.0,1.0);
    float g = 0.62;
    float phase = (1.0-g*g)/(12.56637*pow(1.0+g*g-2.0*g*mu,1.5));
    vec3 direct = sunT * solarIrradiance * (0.058+0.68*phase);
    vec3 ambient = textureLod(skyScatteringTex,skyLutDirectionToUv(vec3(0,1,0)),0.0).rgb;
    vec3 lunar = skyModelMoonColor(-moon.y)*skyModelMoonPhaseDim(cam.sssParams.z,0.35)
               * (0.012*smoothstep(0.0,0.25,moon.y));
    vec3 source = (direct+lunar+0.65*ambient)*mix(1.0,0.30,clamp(cam.weatherParams.x,0.0,1.0));
    vec3 radiance = mix(skyRay,source*cam.highCloudParams1.w,clamp(viewT,0.0,1.0));
    return mix(background,radiance,opacity);
}

#endif
#endif
