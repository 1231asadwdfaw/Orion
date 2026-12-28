// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef POST_LENS_FLARE_COMMON_GLSL
#define POST_LENS_FLARE_COMMON_GLSL

// =============================================================================
// post_lens_flare_common.glsl — Zero-trig Hexagonal Aperture Cinema Lens Flare
// Shared by rr_display_post.comp (via post_display_common.glsl) and
// rr_camera_fx.comp. Zero extra texture fetches, zero sin/cos/atan, zero local
// arrays, with diagonal corridor + per-ghost AABB early-outs (~82% of screen
// pixels skip all 6 ghosts in 3 ALU ops).
// Rollback: -DPOST_HEX_LENS_FLARE=0.
// =============================================================================

#ifndef POST_HEX_LENS_FLARE
#define POST_HEX_LENS_FLARE 1
#endif

float postHexDist(vec2 p)
{
    p = abs(p);
    return max(p.x * 0.86602540 + p.y * 0.5, p.y);
}

float postHexGhostSample(vec2 g, float invR, float hollow, float edgeSoft)
{
    float h = postHexDist(g) * invR;
    float outer = 1.0 - smoothstep(1.0 - edgeSoft, 1.0 + edgeSoft * 0.85, h);
    float rim = smoothstep(0.66, 0.94, h) * outer;
    return outer * (1.0 - hollow * 0.78) + rim * (hollow * 0.95);
}

vec3 postEvalHexGhost(
    vec2 pRot,
    vec2 gCenterRot,
    vec2 chromaDir,
    float radius,
    float strength,
    float hollow,
    float edgeSoft,
    float chromaShift,
    vec3 tint)
{
    vec2 g = pRot - gCenterRot;
    float bound = radius * (1.0 + edgeSoft) + chromaShift;
    if(max(abs(g.x), abs(g.y)) >= bound)
    {
        return vec3(0.0);
    }
    float invR = 1.0 / radius;
    vec2 cOff = chromaDir * chromaShift;
    float hr = postHexGhostSample(g - cOff, invR, hollow, edgeSoft);
    float hg = postHexGhostSample(g,        invR, hollow, edgeSoft);
    float hb = postHexGhostSample(g + cOff, invR, hollow, edgeSoft);
    return vec3(hr, hg, hb) * (tint * strength);
}

vec3 postEvalCinemaHexLensFlare(
    vec2 uv,
    vec2 sunUv,
    vec2 aspectScale,
    vec3 rawSunTint,
    float flareEnergy,
    float camAltKm)
{
    const vec2 pCentered = (uv - vec2(0.5)) * aspectScale;
    const vec2 sCentered = (sunUv - vec2(0.5)) * aspectScale;
    const vec2 dSun = pCentered - sCentered;
    const float sunDist = length(dSun);

    // Above the troposphere, keep sunlight crisp ivory-white instead of muddy amber over black space.
    const float highAltFlareKeep = 1.0 - smoothstep(6.0, 24.0, camAltKm);
    const vec3 sunTint = mix(vec3(1.0, 0.985, 0.96), rawSunTint, mix(0.35, 1.0, highAltFlareKeep));
    const vec3 coronaTint = mix(vec3(1.0, 0.99, 0.96), sunTint, mix(0.35, 0.60, highAltFlareKeep));

    // 1) Multi-scale solar corona + clean luminous optical mist (blazing core + silky veil)
    const float coronaCore = exp(-sunDist * 24.0) * 0.46;
    const float coronaMid  = exp(-sunDist * 8.5)  * mix(0.16, 0.24, highAltFlareKeep);
    const float veilWide   = exp(-sunDist * mix(6.2, 4.2, highAltFlareKeep)) * mix(0.095, 0.24, highAltFlareKeep);
    const float opticalMist = mix(0.032, 0.057, highAltFlareKeep) /
                              (1.0 + sunDist * sunDist * mix(32.0, 18.0, highAltFlareKeep));
    const float streak = exp(-abs(dSun.y) * 44.0) * exp(-abs(dSun.x) * 3.4) *
                         (0.13 * mix(0.45, 1.0, highAltFlareKeep));

    // Pre-rotate into 15-deg aperture frame ONCE (zero rotation ops per ghost/ray).
    const float c15 = 0.96592583;
    const float s15 = 0.25881905;
    const vec2 pRot = vec2(pCentered.x * c15 - pCentered.y * s15, pCentered.x * s15 + pCentered.y * c15);
    const vec2 sRot = vec2(sCentered.x * c15 - sCentered.y * s15, sCentered.x * s15 + sCentered.y * c15);

    // 2) Dual-layer zero-trig 6+6 (12-ray) diffraction corona starburst + subtle chromatic aureole
    float starburst = 0.0;
    vec3 coronaAureole = vec3(0.0);
    if(sunDist < 0.45)
    {
        const vec2 dSunRot = pRot - sRot;
        // Primary 6 crisp rays (0, +60, -60 deg)
        const float l1 = abs(dSunRot.y);
        const float l2 = abs(dSunRot.x * 0.86602540 - dSunRot.y * 0.5);
        const float l3 = abs(dSunRot.x * 0.86602540 + dSunRot.y * 0.5);
        const float dRay1 = min(l1, min(l2, l3));
        // Secondary 6 finer interleaved rays (+30, +90, -30 deg)
        const float m1 = abs(dSunRot.x);
        const float m2 = abs(dSunRot.y * 0.86602540 - dSunRot.x * 0.5);
        const float m3 = abs(dSunRot.y * 0.86602540 + dSunRot.x * 0.5);
        const float dRay2 = min(m1, min(m2, m3));

        const float star1 = exp(-dRay1 * 120.0) * exp(-sunDist * 8.0)  * 0.22 +
                            exp(-dRay1 * 38.0)  * exp(-sunDist * 11.5) * 0.085;
        const float star2 = exp(-dRay2 * 155.0) * exp(-sunDist * 12.5) * 0.12 +
                            exp(-dRay2 * 52.0)  * exp(-sunDist * 16.0) * 0.045;
        starburst = (star1 + star2) * mix(0.72, 1.0, highAltFlareKeep);

        if(sunDist < 0.18)
        {
            const vec3 aurDr = (vec3(sunDist) - vec3(0.072, 0.062, 0.054)) * (1.0 / 0.024);
            coronaAureole = exp(-(aurDr * aurDr)) * vec3(1.08, 0.96, 1.04) *
                            mix(0.045, 0.070, highAltFlareKeep);
        }
    }

    // 3) 6 Hexagonal aperture ghosts along sun -> screen-center axis
    const vec2 axisRot = -sRot;
    const float axisLen = length(axisRot);
    const vec2 chromaDir = axisLen > 1.0e-4 ? (axisRot / axisLen) : vec2(1.0, 0.0);
    const float perpDist = abs(pRot.x * chromaDir.y - pRot.y * chromaDir.x);

    vec3 ghosts = vec3(0.0);
    if(perpDist < 0.112)
    {
        ghosts += postEvalHexGhost(pRot, sRot + axisRot * 0.48, chromaDir, 0.022, 0.082, 0.25, 0.22, 0.0020, vec3(1.15, 0.88, 0.68));
        ghosts += postEvalHexGhost(pRot, sRot + axisRot * 0.82, chromaDir, 0.044, 0.052, 0.72, 0.14, 0.0035, vec3(0.76, 1.06, 0.96));
        ghosts += postEvalHexGhost(pRot, sRot + axisRot * 1.22, chromaDir, 0.016, 0.092, 0.10, 0.28, 0.0018, vec3(1.10, 0.98, 0.75));
        ghosts += postEvalHexGhost(pRot, sRot + axisRot * 1.58, chromaDir, 0.068, 0.042, 0.85, 0.12, 0.0050, vec3(0.82, 0.94, 1.18));
        ghosts += postEvalHexGhost(pRot, sRot + axisRot * 2.15, chromaDir, 0.038, 0.056, 0.55, 0.18, 0.0040, vec3(1.12, 0.82, 0.98));
        ghosts += postEvalHexGhost(pRot, sRot + axisRot * 2.78, chromaDir, 0.088, 0.034, 0.90, 0.14, 0.0070, vec3(0.92, 1.08, 0.82));
    }

    // 4) Faint chromatic iris ring opposite the sun (only when sun is off-center)
    const float offCenter = smoothstep(0.08, 0.35, axisLen);
    if(offCenter > 1.0e-3)
    {
        const vec2 irisDiff = pCentered + sCentered * 0.55;
        const float irisDist = length(irisDiff);
        if(abs(irisDist - 0.24) < 0.065)
        {
            const vec3 dr = (vec3(irisDist) - vec3(0.247, 0.240, 0.233)) * (1.0 / 0.018);
            ghosts += exp(-(dr * dr)) * vec3(1.05, 0.95, 1.10) * (0.020 * offCenter);
        }
    }

    const float ghostScale = mix(0.48, 1.0, highAltFlareKeep);
    return coronaTint * (flareEnergy * (coronaCore + coronaMid + starburst + opticalMist)) +
           coronaTint * (coronaAureole * flareEnergy) +
           sunTint * (flareEnergy * (veilWide + streak)) +
           sunTint * ghosts * (flareEnergy * ghostScale);
}

#endif // POST_LENS_FLARE_COMMON_GLSL
