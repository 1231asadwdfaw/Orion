// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef ORION_SOLAR_RADIANCE_COMMON_GLSL
#define ORION_SOLAR_RADIANCE_COMMON_GLSL
// Camera and Hillaire LUT helpers must be declared before this include.
// Direct solar baseline only. Clouds, occlusion and water stay downstream.
#include "aurora_common.glsl"

float solarElevationOverworld()
{
    return SOLAR_LATITUDE_COS * sin(fract(cam.historyParams.w) * 6.28318530718);
}

float solarRainStrength()
{
    return abs(cam.weatherParams.z - 1.0) < 0.25
        ? clamp(cam.weatherParams.x, 0.0, 1.0) : 0.0;
}

float solarWeatherFactor()
{
    return mix(1.0, 0.10, solarRainStrength());
}

float solarClearScale(float irradianceTOA)
{
    // RT applies 3.2 to the light color before the radiance scale.
    return irradianceTOA / (SKY_HIL_PI * 3.2);
}

float solarCameraRadius()
{
    return SKY_HIL_BOTTOM_KM + max(cam.playerPositionAndWater.y, 0.0) * 0.001 + 0.001;
}

vec3 solarDiskTransmittance(sampler2D lut, float radius, float elevation)
{
    return skyHilTransmittanceToSun(lut, radius, elevation) *
           smoothstep(-0.012, 0.015, elevation);
}

vec3 solarAuroraFill(float elevation)
{
    float auroraNight = smoothstep(-0.06, 0.20, -elevation);
    return AURORA_LIGHT_COLOR *
        (0.35 * AURORA_AMBIENT_STRENGTH * clamp(cam.auroraParams.x, 0.0, 1.0) *
         clamp(cam.auroraParams.y, 0.0, 3.0) * auroraNight);
}
#endif
