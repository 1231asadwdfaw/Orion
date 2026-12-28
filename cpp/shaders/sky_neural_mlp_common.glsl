// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef SKY_NEURAL_MLP_COMMON_GLSL
#define SKY_NEURAL_MLP_COMMON_GLSL

// Full-Spectrum Neural Atmospheric Radiative Transfer v1 (2026-12-06)
// FP16-packed 16 -> 32 (SiLU) -> 32 (+res, SiLU) -> 8 MLP (3,728 B UBO, ZERO local arrays).
// Requires `skyNn` UBO (SkyNeuralWeights) declared prior.

vec4 skyNnSilu4(vec4 z)
{
    return z / (vec4(1.0) + exp(-clamp(z, vec4(-18.0), vec4(18.0))));
}

float skyNnDotPack8(uvec4 pk, vec4 v0, vec4 v1)
{
    vec4 w0 = vec4(unpackHalf2x16(pk.x), unpackHalf2x16(pk.y));
    vec4 w1 = vec4(unpackHalf2x16(pk.z), unpackHalf2x16(pk.w));
    return dot(w0, v0) + dot(w1, v1);
}

vec4 skyNnUnpackBias4(uvec4 pk, int halfSlot)
{
    return (halfSlot == 0)
        ? vec4(unpackHalf2x16(pk.x), unpackHalf2x16(pk.y))
        : vec4(unpackHalf2x16(pk.z), unpackHalf2x16(pk.w));
}

#define SKY_NN_L0_ROW(r) ( \
    skyNnDotPack8(skyNn.W0[(r) * 2 + 0], in0, in1) + \
    skyNnDotPack8(skyNn.W0[(r) * 2 + 1], in2, in3))

#define SKY_NN_L0_VEC4(g) skyNnSilu4(vec4( \
    SKY_NN_L0_ROW((g) * 4 + 0), SKY_NN_L0_ROW((g) * 4 + 1), \
    SKY_NN_L0_ROW((g) * 4 + 2), SKY_NN_L0_ROW((g) * 4 + 3)) + \
    skyNnUnpackBias4(skyNn.b0[(g) >> 1], (g) & 1))

#define SKY_NN_DOT_H32(W, r, h0, h1, h2, h3, h4, h5, h6, h7) ( \
    skyNnDotPack8(W[(r) * 4 + 0], h0, h1) + skyNnDotPack8(W[(r) * 4 + 1], h2, h3) + \
    skyNnDotPack8(W[(r) * 4 + 2], h4, h5) + skyNnDotPack8(W[(r) * 4 + 3], h6, h7))

#define SKY_NN_L1_VEC4(g, h0, h1, h2, h3, h4, h5, h6, h7) skyNnSilu4(vec4( \
    SKY_NN_DOT_H32(skyNn.W1, (g) * 4 + 0, h0, h1, h2, h3, h4, h5, h6, h7), \
    SKY_NN_DOT_H32(skyNn.W1, (g) * 4 + 1, h0, h1, h2, h3, h4, h5, h6, h7), \
    SKY_NN_DOT_H32(skyNn.W1, (g) * 4 + 2, h0, h1, h2, h3, h4, h5, h6, h7), \
    SKY_NN_DOT_H32(skyNn.W1, (g) * 4 + 3, h0, h1, h2, h3, h4, h5, h6, h7)) + \
    skyNnUnpackBias4(skyNn.b1[(g) >> 1], (g) & 1))

void evalSkyAtmosphereMLP8(
    vec4 in0, vec4 in1, vec4 in2, vec4 in3,
    out vec3 outSunTint,
    out float outMoonCool,
    out vec3 outBeltGlow,
    out float outAirglowMod)
{
    vec4 a0 = SKY_NN_L0_VEC4(0);
    vec4 a1 = SKY_NN_L0_VEC4(1);
    vec4 a2 = SKY_NN_L0_VEC4(2);
    vec4 a3 = SKY_NN_L0_VEC4(3);
    vec4 a4 = SKY_NN_L0_VEC4(4);
    vec4 a5 = SKY_NN_L0_VEC4(5);
    vec4 a6 = SKY_NN_L0_VEC4(6);
    vec4 a7 = SKY_NN_L0_VEC4(7);

    vec4 c0 = SKY_NN_L1_VEC4(0, a0, a1, a2, a3, a4, a5, a6, a7) + a0;
    vec4 c1 = SKY_NN_L1_VEC4(1, a0, a1, a2, a3, a4, a5, a6, a7) + a1;
    vec4 c2 = SKY_NN_L1_VEC4(2, a0, a1, a2, a3, a4, a5, a6, a7) + a2;
    vec4 c3 = SKY_NN_L1_VEC4(3, a0, a1, a2, a3, a4, a5, a6, a7) + a3;
    vec4 c4 = SKY_NN_L1_VEC4(4, a0, a1, a2, a3, a4, a5, a6, a7) + a4;
    vec4 c5 = SKY_NN_L1_VEC4(5, a0, a1, a2, a3, a4, a5, a6, a7) + a5;
    vec4 c6 = SKY_NN_L1_VEC4(6, a0, a1, a2, a3, a4, a5, a6, a7) + a6;
    vec4 c7 = SKY_NN_L1_VEC4(7, a0, a1, a2, a3, a4, a5, a6, a7) + a7;

    vec4 ob0 = skyNnUnpackBias4(skyNn.b2[0], 0);
    vec4 ob1 = skyNnUnpackBias4(skyNn.b2[0], 1);

    vec4 raw0 = vec4(
        SKY_NN_DOT_H32(skyNn.W2, 0, c0, c1, c2, c3, c4, c5, c6, c7) + ob0.x,
        SKY_NN_DOT_H32(skyNn.W2, 1, c0, c1, c2, c3, c4, c5, c6, c7) + ob0.y,
        SKY_NN_DOT_H32(skyNn.W2, 2, c0, c1, c2, c3, c4, c5, c6, c7) + ob0.z,
        SKY_NN_DOT_H32(skyNn.W2, 3, c0, c1, c2, c3, c4, c5, c6, c7) + ob0.w);

    vec4 raw1 = vec4(
        SKY_NN_DOT_H32(skyNn.W2, 4, c0, c1, c2, c3, c4, c5, c6, c7) + ob1.x,
        SKY_NN_DOT_H32(skyNn.W2, 5, c0, c1, c2, c3, c4, c5, c6, c7) + ob1.y,
        SKY_NN_DOT_H32(skyNn.W2, 6, c0, c1, c2, c3, c4, c5, c6, c7) + ob1.z,
        SKY_NN_DOT_H32(skyNn.W2, 7, c0, c1, c2, c3, c4, c5, c6, c7) + ob1.w);

    outSunTint = exp(clamp(raw0.xyz, vec3(-0.85), vec3(0.85)));
    outMoonCool = 0.50 + 1.00 / (1.0 + exp(-clamp(raw0.w, -18.0, 18.0)));
    outBeltGlow = 1.50 / (vec3(1.0) + exp(-clamp(raw1.xyz, vec3(-18.0), vec3(18.0))));
    outAirglowMod = 0.40 + 1.40 / (1.0 + exp(-clamp(raw1.w, -18.0, 18.0)));
}

#endif
