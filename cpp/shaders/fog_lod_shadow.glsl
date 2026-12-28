// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Light-space coordinates relative to the camera. Compare each neighbour
// before interpolation so discontinuous caster depths never get averaged.
layout(std430, set = 0, binding = 40) readonly buffer FogLodShadow {
    vec4 light;
    vec4 axisU;
    vec4 axisV;
    float depth[];
} fogLod;

float fogLodVisibility(vec3 relativePos, vec3 lightDir)
{
    if (fogLod.light.w < 0.5 || dot(lightDir, fogLod.light.xyz) < 0.9999) return 1.0;
    vec2 uv = vec2(dot(relativePos, fogLod.axisU.xyz) + fogLod.axisU.w,
                   dot(relativePos, fogLod.axisV.xyz) + fogLod.axisV.w);
    float edge = max(abs(uv.x), abs(uv.y));
    if (edge >= 127.0) return 1.0;
    vec2 pixel = uv + 127.5;
    ivec2 p = ivec2(floor(pixel));
    int i = p.y * 256 + p.x;
    float z = dot(relativePos, fogLod.light.xyz) + 0.65;
    vec4 blocked = step(vec4(z), vec4(fogLod.depth[i],fogLod.depth[i+1],
                                       fogLod.depth[i+256],fogLod.depth[i+257]));
    vec2 f = fract(pixel);
    vec2 rows = mix(blocked.xz, blocked.yw, f.x);
    return 1.0 - mix(rows.x,rows.y,f.y) * (1.0 - smoothstep(116.0,127.0,edge));
}
