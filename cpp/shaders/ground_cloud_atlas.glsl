// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Same alpha atlas as the fog shafts. Ground direct light is also needed
// when the shafts are disabled. None of these tiles depend on camera yaw.
#include "lod_cloud_projection.glsl"
const ivec2 GROUND_TILE = ivec2(0, 96);
const int GROUND_SIZE = 160;
const float GROUND_PITCH = 48.0;

const float GROUND_BLEND_START = 2880.0;
const float GROUND_BLEND_END = 3744.0;

vec2 groundCloudCenter(vec2 eye)
{
    return floor(eye / GROUND_PITCH + 0.5) * GROUND_PITCH;
}

// Index with the intersection of the receiver's solar ray and y=64.
// Fade weights use unsnapped coordinates. Leave a texel of guard space
// for bilinear filtering and the half-pitch shift at a snapped rebase.
float groundCloudAtlas(sampler2D atlas, vec2 eye, vec2 q, float edge)
{
    if (edge >= 10240.0) return 1.0;
    float trans = 1.0;
    if (edge < GROUND_BLEND_END)
    {
        vec2 texel = vec2(GROUND_TILE) + 0.5 * float(GROUND_SIZE)
                   + ((eye - groundCloudCenter(eye)) + q) / GROUND_PITCH;
        trans = textureLod(atlas, texel / 256.0, 0.0).a;
    }
    if (edge > GROUND_BLEND_START && edge < 5888.0)
    {
        vec2 texel = vec2(0.5 * float(LOD_CLOUD_SIZE))
                   + ((eye - lodCloudCenter(eye)) + q) / LOD_CLOUD_PITCH;
        float middle = textureLod(atlas, texel / 256.0, 0.0).a;
        trans = mix(trans, middle, smoothstep(GROUND_BLEND_START, GROUND_BLEND_END, edge));
    }
    if (edge > 4992.0)
    {
        vec2 texel = vec2(LOD_OUTER_TILE) + 0.5 * float(LOD_OUTER_SIZE)
                   + ((eye - lodOuterCenter(eye)) + q) / LOD_OUTER_PITCH;
        float outer = textureLod(atlas, texel / 256.0, 0.0).a;
        trans = mix(trans, outer, smoothstep(4992.0, 5888.0, edge));
    }
    return mix(trans, 1.0, smoothstep(8192.0, 10240.0, edge));
}
