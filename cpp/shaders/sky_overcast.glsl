// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Shared by the sky dome and aerial perspective, in linear radiance.
// Absolute contribution of preset 10, including interrupted transitions.
float overcastMistWeight()
{
    return clamp(cam.skyParams1.y - 1.0, 0.0, 1.0 - cam.skyParams1.z);
}

float overcastAfternoon()
{
    return 1.0 - smoothstep(-0.2, 0.2, cos(fract(cam.historyParams.w) * 6.28318530718));
}

vec3 dryOvercastLight(vec3 light, float sunY)
{
    float amount = 1.0 - cam.skyParams1.z;
    if (amount <= 0.0) return light;

    // Silver morning, neutral noon, cool afternoon and a longer blue dusk.
    float pm = overcastAfternoon();
    float day = smoothstep(-0.16, -0.035, sunY);
    float low = 1.0 - smoothstep(0.02, 0.32, sunY);
    float shoulder = 1.0 - smoothstep(0.28, 0.65, sunY);
    vec3 noon = vec3(0.97, 1.0, 1.065);
    vec3 silver = mix(vec3(0.93, 1.0, 1.13), vec3(0.86, 1.0, 1.26), pm);
    vec3 twilight = mix(vec3(0.76, 1.0, 1.49), vec3(0.54, 0.98, 2.08), pm);
    float humid = overcastMistWeight() / amount;
    vec3 dryDay = mix(vec3(0.985, 1.0, 1.035), vec3(0.94, 1.0, 1.11), shoulder);
    vec3 wetDay = mix(noon, silver, shoulder) * vec3(0.91, 0.97, 1.07);
    vec3 dryTwilight = mix(vec3(0.85, 1.0, 1.32), vec3(0.68, 1.0, 1.72), pm);
    vec3 tint = mix(mix(dryDay, wetDay, humid), mix(dryTwilight, twilight, humid), low);
    tint = mix(vec3(0.57, 0.81, 1.46), tint, day);
    float luma = dot(light, vec3(0.2126, 0.7152, 0.0722));
    vec3 sky = mix(light, tint * luma, mix(0.56, mix(0.76, 0.97, low), day));
    // Lift skylight through existing visibility and GI, retaining occlusion.
    float diffuseGain = 1.0 + day * mix(0.17, 0.06, low);
    return mix(light, sky * diffuseGain, amount);
}
