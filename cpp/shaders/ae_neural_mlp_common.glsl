// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef AE_NEURAL_MLP_COMMON_GLSL
#define AE_NEURAL_MLP_COMMON_GLSL

// 1-Thread Residual Neural Auto Exposure MLP v1 (2026-12-06)
// FP16-packed 16 -> 16 (SiLU) -> 16 (+res, SiLU) -> 4 MLP (1,232 B UBO, ZERO local arrays).
// Requires `aeNn` UBO (AeNeuralWeights) declared prior.

vec4 aeNnSilu4(vec4 z)
{
    return z / (vec4(1.0) + exp(-clamp(z, vec4(-18.0), vec4(18.0))));
}

float aeNnTanh1(float z)
{
    float e = exp(-2.0 * clamp(z, -9.0, 9.0));
    return (1.0 - e) / (1.0 + e);
}

float aeNnDotPack8(uvec4 pk, vec4 v0, vec4 v1)
{
    vec4 w0 = vec4(unpackHalf2x16(pk.x), unpackHalf2x16(pk.y));
    vec4 w1 = vec4(unpackHalf2x16(pk.z), unpackHalf2x16(pk.w));
    return dot(w0, v0) + dot(w1, v1);
}

vec4 aeNnUnpackBias4(uvec4 pk, int halfSlot)
{
    return (halfSlot == 0)
        ? vec4(unpackHalf2x16(pk.x), unpackHalf2x16(pk.y))
        : vec4(unpackHalf2x16(pk.z), unpackHalf2x16(pk.w));
}

#define AE_NN_L0_ROW(r) ( \
    aeNnDotPack8(aeNn.W0[(r) * 2 + 0], in0, in1) + \
    aeNnDotPack8(aeNn.W0[(r) * 2 + 1], in2, in3))

#define AE_NN_L0_VEC4(g) aeNnSilu4(vec4( \
    AE_NN_L0_ROW((g) * 4 + 0), AE_NN_L0_ROW((g) * 4 + 1), \
    AE_NN_L0_ROW((g) * 4 + 2), AE_NN_L0_ROW((g) * 4 + 3)) + \
    aeNnUnpackBias4(aeNn.b0[(g) >> 1], (g) & 1))

#define AE_NN_DOT_H16(W, r, h0, h1, h2, h3) ( \
    aeNnDotPack8(W[(r) * 2 + 0], h0, h1) + \
    aeNnDotPack8(W[(r) * 2 + 1], h2, h3))

#define AE_NN_L1_VEC4(g, h0, h1, h2, h3) aeNnSilu4(vec4( \
    AE_NN_DOT_H16(aeNn.W1, (g) * 4 + 0, h0, h1, h2, h3), \
    AE_NN_DOT_H16(aeNn.W1, (g) * 4 + 1, h0, h1, h2, h3), \
    AE_NN_DOT_H16(aeNn.W1, (g) * 4 + 2, h0, h1, h2, h3), \
    AE_NN_DOT_H16(aeNn.W1, (g) * 4 + 3, h0, h1, h2, h3)) + \
    aeNnUnpackBias4(aeNn.b1[(g) >> 1], (g) & 1))

// Returns (deltaKeyEV, trimLowShift, trimHighShift, speedMul)
vec4 evalAeResidualMLP4(vec4 in0, vec4 in1, vec4 in2, vec4 in3)
{
    vec4 a0 = AE_NN_L0_VEC4(0);
    vec4 a1 = AE_NN_L0_VEC4(1);
    vec4 a2 = AE_NN_L0_VEC4(2);
    vec4 a3 = AE_NN_L0_VEC4(3);

    vec4 c0 = AE_NN_L1_VEC4(0, a0, a1, a2, a3) + a0;
    vec4 c1 = AE_NN_L1_VEC4(1, a0, a1, a2, a3) + a1;
    vec4 c2 = AE_NN_L1_VEC4(2, a0, a1, a2, a3) + a2;
    vec4 c3 = AE_NN_L1_VEC4(3, a0, a1, a2, a3) + a3;

    vec4 ob = aeNnUnpackBias4(aeNn.b2[0], 0);
    vec4 raw = vec4(
        AE_NN_DOT_H16(aeNn.W2, 0, c0, c1, c2, c3) + ob.x,
        AE_NN_DOT_H16(aeNn.W2, 1, c0, c1, c2, c3) + ob.y,
        AE_NN_DOT_H16(aeNn.W2, 2, c0, c1, c2, c3) + ob.z,
        AE_NN_DOT_H16(aeNn.W2, 3, c0, c1, c2, c3) + ob.w);

    return vec4(
        1.10 * aeNnTanh1(raw.x),
        0.08 * aeNnTanh1(raw.y),
        0.08 * aeNnTanh1(raw.z),
        0.65 + 0.85 / (1.0 + exp(-clamp(raw.w, -18.0, 18.0))));
}

#endif
