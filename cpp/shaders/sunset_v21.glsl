// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Linear-light transfer from cloud_lab/twilight/v21/{solar,cloud}.glsl.
// Sunset has negative solar X. The day/night cutoffs are outside both
// smooth lobes. No per-frame sampling, thresholds on pixels, or history.
vec3 sunsetV21(vec3 rgb, vec3 ray, vec3 sun, vec3 weather, float mode, bool cloud)
{
    if (mode <= 0.5 || abs(weather.z - 1.0) >= 0.25 || sun.x >= 0.0 ||
        sun.y <= -0.099 || sun.y >= 0.1564)
        return rgb;

    float clear = 1.0 - smoothstep(0.0, 1.0, max(weather.x, weather.y));
    float gold = clear * smoothstep(-0.014, 0.006, sun.y) * (1.0 - smoothstep(0.052, 0.1564, sun.y));
    float rose = clear * (1.0 - smoothstep(-0.037, 0.001, sun.y)) * smoothstep(-0.099, -0.041, sun.y);
    float lobe = smoothstep(0.13, 0.98, dot(ray, sun)) * (1.0 - smoothstep(0.08, 0.61, ray.y));
    const vec3 key = vec3(0.2126, 0.7152, 0.0722);
    const vec3 pink = vec3(1.0, 0.255, 0.48);
    float y = dot(rgb, key);
    if (cloud)
    {
        vec3 warm = rgb * vec3(1.16, 1.15, 0.66);
        warm *= y / max(1.e-9, dot(warm, key));
        return mix(rgb, warm, gold * (0.35 + 0.65 * lobe))
             + rose * (0.09 + 0.91 * lobe) * y * pink * 1.03;
    }
    const vec3 amber = vec3(1.0, 0.48, 0.115);
    return mix(rgb, amber * (y / dot(amber, key)), 0.44 * gold * lobe)
         + pink * (1.04 * rose * lobe * y);
}
