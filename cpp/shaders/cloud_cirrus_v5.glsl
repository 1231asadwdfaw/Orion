#ifndef CLOUD_CIRRUS_V5_GLSL
#define CLOUD_CIRRUS_V5_GLSL

// 2026-11-21 统一风场：唯一宿主 volumetric_clouds_v5.comp 在 include 本文件前
// 已声明 cam（camera_ubo.glsl@9）。
#include "wind_common.glsl"

// High-altitude icy cirrus veil shader for volumetric_clouds_v5.comp.
// Fixes the Y/Z swizzle bug in legacy high_cloud_field.glsl, uses anisotropic
// curl-sheared ice filaments, distance-aware LOD to prevent horizon aliasing,
// and real sky LUT + twilight afterglow shading.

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
        smoothstep(0.04, 0.28, cirrusAmount) *
        (1.0 - smoothstep(0.62, 0.95, cirrusAmount)) *
        smoothstep(isSun ? 0.02 : 0.04, isSun ? 0.16 : 0.18, lightElev) *
        (1.0 - rain) *
        clamp(haloStrength, 0.0, 2.0);

    vec3 haloRGB = vec3(
        cirrusAsymHalo(theta, 0.3760),
        cirrusAsymHalo(theta, 0.3812),
        cirrusAsymHalo(theta, 0.3892));

    vec3 sundogRGB = vec3(0.0);
    if(isSun)
    {
        float sundogSun = smoothstep(0.01, 0.10, lightElev) * (1.0 - smoothstep(0.28, 0.48, lightElev));
        float sundogElev = exp(-pow((direction.y - lightElev) / 0.045, 2.0));
        float sundogAng = exp(-pow((theta - 0.405) / 0.035, 2.0));
        sundogRGB = vec3(1.18, 1.00, 0.78) * (sundogSun * sundogElev * sundogAng * 0.45);
    }
    else
    {
        // Cool-silver 22 deg lunar ice halo at night
        haloRGB = vec3(dot(haloRGB, vec3(0.30, 0.59, 0.11))) * vec3(0.86, 0.92, 1.06) * 0.55;
    }

    return (haloRGB * 0.32 + sundogRGB) * haloGate;
}

bool cirrusIntersectSphere(vec3 origin, vec3 dir, vec3 center, float radius, out float t)
{
    vec3 oc = origin - center;
    float b = dot(oc, dir);
    float c = dot(oc, oc) - radius * radius;
    float h = b * b - c;
    if(h < 0.0)
    {
        t = 1.0e6;
        return false;
    }
    float s = sqrt(h);
    float t0 = -b - s;
    float t1 = -b + s;
    t = (t0 > 0.0) ? t0 : t1;
    return t > 0.0;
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

    // Sphere centered strictly below player XZ anchor with vertical Y radius offset (fixed Y/Z swizzle).
    vec3 sphereCenter = vec3(cam.cloudParams3.x, cam.cloudParams0.x - TYNDALL_RADIUS, cam.cloudParams3.y);
    float cirrusAlt = cam.cloudParams0.y + heightOffset;
    float shellRadius = TYNDALL_RADIUS + cirrusAlt;

    float t;
    if(!cirrusIntersectSphere(origin, direction, sphereCenter, shellRadius, t))
    {
        return vec4(0.0, 0.0, 0.0, 1.0);
    }
    if(t > maxSceneDist || t > 240000.0)
    {
        return vec4(0.0, 0.0, 0.0, 1.0);
    }

    vec3 hitPos = origin + direction * t;
    vec3 localUp = normalize(hitPos - sphereCenter);

    // Horizon fade & rain attenuation (cirrus is subtle/obscured during heavy downpours)
    float rain = clamp(cam.weatherParams.x, 0.0, 1.0);
    float horizonAlpha = smoothstep(0.008, 0.085, abs(direction.y));
    float distFade = exp(-t / fadeDistance) * horizonAlpha * mix(1.0, 0.35, rain);
    if(distFade <= 0.003)
    {
        return vec4(0.0, 0.0, 0.0, 1.0);
    }

    float cTime = max(uintBitsToFloat(cam.padding), 0.0);
    // 2026-11-21 统一风场：方向改读 cam.windParams.x（windDirXZ），无效回落
    // ≈原方向（原 normalize(0.86,0.51) 与出厂 0.862/0.507 同族，差 <0.5°）。
    vec2 windDir = windDirXZ();
    vec2 perpDir = vec2(-windDir.y, windDir.x);
    vec2 wind = windDir * (speed * cTime * 16.0);

    vec2 xz = hitPos.xz + wind;
    // Rotate into anisotropic wind-aligned frame (elongate filaments along upper jet stream)
    vec2 pAligned = vec2(dot(xz, windDir) * 0.28, dot(xz, perpDir) * 1.15);
    float baseFreq = 0.000065 / scale;
    float baseLod = clamp(log2(max(t * max(pixelAngle, 1.0e-4) * baseFreq * 96.0, 1.0)), 0.0, 5.0);

    // Macro patch mask (avoids covering the entire sky uniformly) & morphology selector
    vec4 macroS = textureLod(cloudAtlas, (hitPos.xz + wind * 0.4) * (baseFreq * 0.14), 0.0);
    float macroMask = macroS.r;
    float morphMix = clamp(cam.highCloudParams2.z, 0.0, 1.0);
    float autoMackerel = smoothstep(0.52, 0.82, macroS.g) * 0.85;
    float mackerelMask = clamp(
        mix(autoMackerel, 1.0, clamp((morphMix - 0.35) / 0.65, 0.0, 1.0)) * smoothstep(0.0, 0.35, morphMix),
        0.0, 1.0);
    float regionMask = smoothstep(1.0 - coverage * 1.15, 1.0 - coverage * 0.35 + 0.20, macroMask);
    if(regionMask <= 0.005)
    {
        return vec4(0.0, 0.0, 0.0, 1.0);
    }

    // Domain-shear curl warp for wispy mare's tail tendrils
    vec2 curlSample = textureLod(cloudWorley, vec3(pAligned * (baseFreq * 0.85), 0.31), baseLod).rg * 2.0 - 1.0;
    vec2 pWarped = pAligned * baseFreq + curlSample * 0.065;

    // Dual-morphology ice-cloud FBM: silky fibratus/uncinus filaments + cirrocumulus mackerel ripples
    vec2 shearStep = vec2(curlSample.y, -curlSample.x) * 0.04 + vec2(0.17, 0.31);
    vec2 q0 = pWarped;
    vec4 s0 = textureLod(baseTex, vec3(q0.x, 0.43, q0.y), baseLod);
    float fil0 = mix(s0.r, s0.a, 0.58);
    float f0 = 1.0 - abs(fil0 * 2.0 - 1.0);
    float wave = 0.5 + 0.5 * sin(pWarped.x * 38.0 + curlSample.x * 3.2);
    float mac0 = s0.b * mix(0.65, 1.15, wave);
    float fbm = 0.55 * mix(mix(fil0, f0 * f0, 0.65), mac0, mackerelMask * 0.62);
    float wSum = 0.55;

    if(octaves >= 2)
    {
        vec2 q1 = q0 * 2.15 + shearStep;
        vec2 s1 = textureLod(cloudWorley, vec3(q1.x * 0.9, 0.31, q1.y * 0.9),
            clamp(baseLod + 0.5, 0.0, 5.0)).rg;
        float f1 = 1.0 - abs(s1.r * 2.0 - 1.0);
        fbm += 0.264 * mix(s1.r, f1 * f1, 0.65);
        wSum += 0.264;

        if(octaves >= 3 && baseLod < 2.2)
        {
            vec2 q2 = q1 * 2.15 + shearStep;
            vec2 s2 = textureLod(cloudWorley, vec3(q2.x * 0.9, 0.57, q2.y * 0.9),
                clamp(baseLod + 1.1, 0.0, 5.0)).rg;
            float f2 = 1.0 - abs(s2.r * 2.0 - 1.0);
            fbm += 0.127 * mix(s2.r, f2 * f2, 0.65);
            wSum += 0.127;

            if(octaves >= 4)
            {
                float microS = mix(s1.g, s2.g, 0.65);
                float f3 = 1.0 - abs(microS * 2.0 - 1.0);
                fbm += 0.061 * mix(microS, f3 * f3, 0.65);
                wSum += 0.061;
            }
        }
    }
    fbm /= max(wSum, 1.0e-4);

    float thresh = mix(0.76, 0.32, coverage * regionMask);
    float veil = smoothstep(0.32, 0.78, s0.r) * regionMask * 0.18 * coverage;
    float cirrusAmount = clamp((smoothstep(thresh, thresh + 0.26, fbm) * regionMask + veil * (1.0 - 0.5 * mackerelMask)) * distFade, 0.0, 1.0);
    if(cirrusAmount <= 0.002)
    {
        return vec4(0.0, 0.0, 0.0, 1.0);
    }

    float opticalDepth = densityKnob * 0.24 * cirrusAmount / max(abs(direction.y), 0.08);
    float alpha = clamp(1.0 - exp(-opticalDepth), 0.0, 0.88);
    if(alpha <= 0.002)
    {
        return vec4(0.0, 0.0, 0.0, 1.0);
    }
    outDistance = t;

    // Curved-Earth high-altitude solar persistence & Neural Cirrus Radiative Transfer v1
    float hitSunCos = dot(lightDir, localUp);
    float highSunVis = sunIsDirectLight
        ? smoothstep(-0.095, 0.025, hitSunCos)
        : smoothstep(-0.04, 0.06, hitSunCos);

    // 1-tap sun-ward directional self-shadowing for crisp sunlit leading edges
    float sunShadow = 1.0;
    if(cirrusAmount > 0.04 && t < 80000.0 && (highSunVis > 0.02 || sunElevation > -0.14))
    {
        vec2 qSun = q0 + vec2(dot(lightDir.xz, windDir) * 0.28, dot(lightDir.xz, perpDir) * 1.15) * (baseFreq * 950.0);
        float sunDensity = textureLod(baseTex, vec3(qSun.x, 0.43, qSun.y), min(baseLod + 0.6, 5.0)).r;
        sunShadow = exp(-max(sunDensity - 0.30, 0.0) * (1.15 * densityKnob));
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
        morphMix,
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
        (vec3(nnMsForward) + haloAndSundogRGB * 0.58) * sunShadow * selfTrans * rainAtten;

    // Civil twilight / Blue Hour curved-Earth solar afterglow over Earth's shadow
    if(!sunIsDirectLight && sunElevation > -0.14)
    {
        float afterglowVis = smoothstep(-0.11, -0.01, hitSunCos);
        directLit += afterglowSunColor * afterglowVis * nnDirectTint * nnMsForward *
            sunShadow * selfTrans * rainAtten;
    }

    // Fiery mackerel underside + curved-Earth shadow silhouette coupling
    float mackerelEarthVis = 1.0;
    if(mackerelMask > 0.15 && sunElevation < 0.16 && sunElevation > -0.095)
    {
        float rHitKm = length(hitPos - sphereCenter) * 0.001;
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
