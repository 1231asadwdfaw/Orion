// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Radiance of a water column, shared by traced receivers, missing seabed
// rays and the distant raster surface. Does not include surface reflection.
vec3 waterColumnLight(vec3 sigmaT,vec3 sigmaS,vec3 currentDirection,float opticalLength,
                      vec3 directSunVis,float openSkyGate,vec3 skyZenith)
{
    const float WATER_IOR=1.33;
    const float WATER_F0=0.0200593;
    const vec3 singleScatAlbedo = sigmaS / max(sigmaT, vec3(1.0e-5));
    const vec3 skyLightDir = getTimeDrivenSkyLightDirection();
    const float muV = max(abs(currentDirection.y), 0.15);
    const float sinAirSq = max(0.0, 1.0 - skyLightDir.y * skyLightDir.y);
    const float muS = sqrt(max(1.0 - sinAirSq / (WATER_IOR * WATER_IOR), 0.16));
    const float kDepth = 1.0 + muV / muS;

    const float scatterCos = dot(currentDirection, skyLightDir);
    vec3 volumePhase;
    if(cam.waterParams.w > 0.5)
    {
        float rayleigh = (3.0 / (4.0 * 3.14159265359)) *
            (1.0 + scatterCos * scatterCos);
        float mie = min(underwaterHGPhase(scatterCos, 0.65), 1.6);
        vec3 phase3 = vec3(0.18, 0.42, 1.0) * (rayleigh * 0.12) +
            vec3(mie * 0.88);
        volumePhase = mix(phase3, vec3(0.26), 0.45);
    }
    else
    {
        volumePhase = vec3(
            mix(min(underwaterHGPhase(scatterCos, 0.6), 1.4), 0.25, 0.45));
    }

    const float waterEntryCos = clamp(skyLightDir.y, 0.0, 1.0);
    const float waterEntryOmc = 1.0 - waterEntryCos;
    const float waterEntryOmc2 = waterEntryOmc * waterEntryOmc;
    const float waterEntryFresnel = WATER_F0 +
        (1.0 - WATER_F0) * (waterEntryOmc2 * waterEntryOmc2 * waterEntryOmc);

    const vec3 directIntegral =
        (vec3(1.0) - exp(-sigmaT * (kDepth * opticalLength))) / kDepth;
    const vec3 directInScatter =
        getTimeDrivenSkyLightColor() * 3.2 * getTimeDrivenSkyLightRadianceScale() *
        (1.0 - waterEntryFresnel) * directSunVis *
        singleScatAlbedo * volumePhase * directIntegral;

    const vec3 ambientIntegral = vec3(1.0) - exp(-sigmaT * opticalLength);
    const vec3 ambientInScatter =
        skyZenith * 0.22 * openSkyGate * singleScatAlbedo * ambientIntegral;

#if WATER_NEURAL_VOLUME_LUT
    float wvDepthU = clamp(sqrt(clamp(opticalLength, 0.0, 64.0) / 64.0), 0.0, 1.0);
    float wvMuVU = clamp((muV - 0.08) / 0.92, 0.0, 1.0);
    float wvScatterU = clamp(scatterCos * 0.5 + 0.5, 0.0, 1.0);
    vec4 wvMs = clamp(
        textureLod(waterVolumeLut, vec3(wvDepthU, wvMuVU, wvScatterU), 0.0),
        vec4(0.85), vec4(3.0, 3.0, 3.0, 2.5));
    return (directInScatter * wvMs.rgb + ambientInScatter * wvMs.a);
#else
    return (directInScatter + ambientInScatter);
#endif
}

vec3 deepColumnLight(vec3 absorption,vec3 scatter,vec3 dir,float path,
                 vec3 sunlight,float skyOpen,vec3 zenith)
{
    vec3 sigmaA=absorption*1.35*vec3(1.12,1.14,0.94);
    vec3 sigmaS=scatter*waterScatteringAmount()*0.35*vec3(0.80,0.92,1.04);
    return waterColumnLight(sigmaA+sigmaS,sigmaS,dir,path,sunlight,skyOpen,zenith);
}
