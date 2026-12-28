// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef UNDERWATER_JITTER_GLSL
#define UNDERWATER_JITTER_GLSL
// Multiplying a linear pixel index by one constant leaves directional peaks
// after upscaling. Scramble each 2x2 quad, with one sample per depth quartile.
uint waterMixBits(uint v)
{
    v ^= v >> 16u;
    v *= 0x7feb352du;
    v ^= v >> 15u;
    v *= 0x846ca68bu;
    return v ^ (v >> 16u);
}

float waterMarchJitter(ivec2 pixel, uint frame)
{
    uvec2 p = uvec2(pixel);
    uint quad = waterMixBits((p.x >> 1u) | ((p.y >> 1u) << 16u));
    uint lane = (p.x & 1u) | ((p.y & 1u) << 1u);
    // Randomly choose the nonzero differences for the two axes. This
    // covers all 24 permutations without a table or a fixed Bayer pattern.
    uint dx = 1u + quad % 3u;
    uint dy = 1u + (dx + ((quad >> 8u) & 1u)) % 3u;
    uint bin = (quad >> 30u) ^ ((lane & 1u) * dx) ^ ((lane >> 1u) * dy);
    float u = float(waterMixBits(quad + lane * 0x9e3779b9u) >> 8u) * (1.0 / 16777216.0);
    return fract((float(bin) + u) * 0.25 + float(frame & 1023u) * 0.61803398875);
}
#endif
