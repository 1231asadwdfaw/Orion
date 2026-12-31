// SPDX-License-Identifier: Apache-2.0
#ifndef SKY_NLC_GLSL
#define SKY_NLC_GLSL

// Mesospheric ice. Coordinates, wavelengths and projected footprints in km.
// One optical sheet. Advect the envelope and let wave crests travel through it.
float nlcColumn(vec2 pos, float footprint)
{
    float seconds = max(uintBitsToFloat(cam.padding), 0.0);
    vec2 p = mat2(0.8, -0.6, 0.6, 0.8) * pos - seconds * vec2(0.041, 0.009);
    float broad = cirrusNoise(p / vec2(185.0, 109.0) + vec2(14.7, -8.2));
    float bend = cirrusNoise(p / vec2(92.0, 76.0) + 37.3);
    vec2 q = p + vec2(31.0 * broad, 34.0 * bend + 17.0 * broad);
    float banks = cirrusNoise(q / vec2(78.0, 27.0) - 21.6);
    float cover = smoothstep(0.32, 0.72, mix(broad, banks, 0.51));
    if(cover < 0.001) return 0.0;

    float folds = cirrusNoise(q / vec2(26.0, 13.0) + 5.9);
    float y = q.y + 5.0 * folds;
    float streaks = cirrusNoise(vec2(q.x / 33.0, y / 5.8));
    float phase = 0.45 * y + 0.065 * q.x + 3.7 * banks - 0.014 * seconds;
    float wave = 0.5 + 0.5 * sin(phase);
    float resolved = 1.0 - smoothstep(1.3, 5.0, footprint);
    float ribbons = mix(0.3125, wave * wave * wave, resolved);
    float fine = 1.0 - smoothstep(0.35, 1.65, footprint);
    float threads = 0.5;
    if(fine > 0.0)
    {
        float shear = cirrusNoise(vec2(q.x / 12.0, y / 3.5) + 17.4);
        float ripple = sin(2.46 * phase + 0.24 * q.x + 4.0 * shear + 0.021 * seconds);
        threads += fine * (0.31 * ripple + 0.38 * (shear - 0.5));
    }
    float veil = smoothstep(0.21, 0.84, 0.64 * streaks + 0.36 * folds);
    return cover * (0.055 + veil * (0.23 + 0.96 * ribbons + 0.56 * threads));
}

vec3 noctilucentRadiance(vec3 origin, vec3 ray, vec3 sun, float irradiance, float pixel)
{
    // Cheap rejection outside twilight. Keep the ice independent of cirrus coverage.
    if(sun.y >= -0.052 || sun.y <= -0.32 || abs(cam.weatherParams.z - 1.0) >= 0.25)
        return vec3(0.0);
    float h = max(origin.y * 0.001, 0.001);
    const float layer = 20.0;
    float planet = SKY_HIL_BOTTOM_KM / clamp(cam.cloudShapeParams.w >= 0.5 ? cam.cloudShapeParams.w : 4.5, 1.0, 12.0);
    float r = planet + h;
    float shell = planet + layer;
    bool outside = h >= layer;
    if(outside && ray.y >= 0.0) return vec3(0.0);
    float gate = smoothstep(0.052, 0.111, -sun.y) * smoothstep(-0.32, -0.24, sun.y)
               * (1.0 - smoothstep(0.08, 0.85, cam.weatherParams.x) * (1.0 - smoothstep(2.0, 10.0, h)));
    if(!outside)
        gate *= smoothstep(0.004, 0.048, ray.y - skyHilHorizonMu(SKY_HIL_BOTTOM_KM + h));
    if(gate <= 0.0) return vec3(0.0);

    // Exit from below, nearest entry from orbit. Avoid cancellation near the sheet.
    float delta = (layer - h) * (shell + r);
    float b = r * ray.y;
    float disc = b * b + delta;
    if(disc <= 0.0) return vec3(0.0);
    float root = sqrt(disc);
    float t = outside ? -delta / (root - b) : (b < 0.0 ? root - b : delta / (root + b));
    gate *= smoothstep(0.0, 0.35, t) * smoothstep(0.0, 0.04, root / shell);
    float mu = dot(ray, sun);
    float localSun = min((r * sun.y + t * mu) / shell, 0.0);
    // Map only the solar path height to mesospheric optical coordinates.
    // The shell, observer, intersection and Earth shadow all use world geometry.
    const float opticalScale = 83.0 / layer;
    float tangentHeight = shell * sqrt(max(0.0, 1.0 - localSun * localSun)) - planet;
    float tangent = SKY_HIL_BOTTOM_KM + tangentHeight * opticalScale;
    gate *= smoothstep(1.0, 11.0, tangent - SKY_HIL_BOTTOM_KM);
    if(gate <= 0.0) return vec3(0.0);

    float incidence = max(root / shell, 0.16);
    vec2 pos = (origin.xz - cam.cloudParams3.xy) * 0.001 + t * ray.xz;
    float column = nlcColumn(pos * opticalScale, pixel * t * opticalScale / incidence);
    if(column <= 0.0) return vec3(0.0);

    // The LUT ends at 60 km. A grazing solar chord through the atmosphere
    // consists of two identical tangent-to-space paths. Never sample at 83 km.
    vec3 solar = vec3(1.0);
    if(tangent < SKY_HIL_TOP_KM)
    {
        vec3 halfPath = skyHilTransmittanceToTop(skyTransmittanceTex, tangent, 0.0);
        solar = halfPath * halfPath;
    }
    // Above the layer, trace back from the ice towards space. Keep LUT radii in range.
    float eyeR = SKY_HIL_BOTTOM_KM + min(h, SKY_HIL_TOP_KM - SKY_HIL_BOTTOM_KM);
    float iceR = SKY_HIL_BOTTOM_KM + layer;
    vec3 viewT;
    if(outside)
    {
        viewT = skyHilTransmittanceToTop(skyTransmittanceTex, iceR, root / shell);
        if(eyeR < SKY_HIL_TOP_KM)
            viewT /= max(skyHilTransmittanceToTop(skyTransmittanceTex, eyeR, -ray.y), vec3(1e-5));
    }
    else
    {
        viewT = skyHilTransmittanceToTop(skyTransmittanceTex, eyeR, ray.y)
              / max(skyHilTransmittanceToTop(skyTransmittanceTex, iceR, root / shell), vec3(1e-5));
    }
    viewT = clamp(viewT, 0.0, 1.0);
    // Optically thin single scattering. Effective RGB depth tuned for twilight exposure.
    float phase = 0.0596831 * (1.0 + mu * mu);
    vec3 depth = vec3(0.00105, 0.00210, 0.00415);
    return solar * viewT * depth * (irradiance * phase * gate * column / incidence);
}
#endif
