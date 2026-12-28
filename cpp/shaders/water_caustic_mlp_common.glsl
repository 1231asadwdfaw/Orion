// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef WATER_CAUSTIC_MLP_COMMON_GLSL
#define WATER_CAUSTIC_MLP_COMMON_GLSL

// Neural Water Caustic Photon-Splat Resolve v1 (2026-12-06)
// FP16-packed 16 -> 16 (SiLU) -> 16 (+res, SiLU) -> 4 MLP (1,232 B UBO, ZERO local arrays).
// Requires `causticNn` UBO (WaterCausticNeuralWeights) declared prior.

vec4 causticNnSilu4(vec4 z)
{
    return z / (vec4(1.0) + exp(-clamp(z, vec4(-18.0), vec4(18.0))));
}

float causticNnDotPack8(uvec4 pk, vec4 v0, vec4 v1)
{
    vec4 w0 = vec4(unpackHalf2x16(pk.x), unpackHalf2x16(pk.y));
    vec4 w1 = vec4(unpackHalf2x16(pk.z), unpackHalf2x16(pk.w));
    return dot(w0, v0) + dot(w1, v1);
}

vec4 causticNnUnpackBias4(uvec4 pk, int halfSlot)
{
    return (halfSlot == 0)
        ? vec4(unpackHalf2x16(pk.x), unpackHalf2x16(pk.y))
        : vec4(unpackHalf2x16(pk.z), unpackHalf2x16(pk.w));
}

#define CAUSTIC_NN_L0_ROW(r) ( \
    causticNnDotPack8(causticNn.W0[(r) * 2 + 0], in0, in1) + \
    causticNnDotPack8(causticNn.W0[(r) * 2 + 1], in2, in3))

#define CAUSTIC_NN_L0_VEC4(g) causticNnSilu4(vec4( \
    CAUSTIC_NN_L0_ROW((g) * 4 + 0), CAUSTIC_NN_L0_ROW((g) * 4 + 1), \
    CAUSTIC_NN_L0_ROW((g) * 4 + 2), CAUSTIC_NN_L0_ROW((g) * 4 + 3)) + \
    causticNnUnpackBias4(causticNn.b0[(g) >> 1], (g) & 1))

#define CAUSTIC_NN_DOT_H16(W, r, h0, h1, h2, h3) ( \
    causticNnDotPack8(W[(r) * 2 + 0], h0, h1) + \
    causticNnDotPack8(W[(r) * 2 + 1], h2, h3))

#define CAUSTIC_NN_L1_VEC4(g, h0, h1, h2, h3) causticNnSilu4(vec4( \
    CAUSTIC_NN_DOT_H16(causticNn.W1, (g) * 4 + 0, h0, h1, h2, h3), \
    CAUSTIC_NN_DOT_H16(causticNn.W1, (g) * 4 + 1, h0, h1, h2, h3), \
    CAUSTIC_NN_DOT_H16(causticNn.W1, (g) * 4 + 2, h0, h1, h2, h3), \
    CAUSTIC_NN_DOT_H16(causticNn.W1, (g) * 4 + 3, h0, h1, h2, h3)) + \
    causticNnUnpackBias4(causticNn.b1[(g) >> 1], (g) & 1))

void evalWaterCausticMLP4(
    vec4 in0, vec4 in1, vec4 in2, vec4 in3,
    out float outSharpW,
    out float outRidgeBoost,
    out float outTroughScale,
    out float outHdrScale)
{
    vec4 a0 = CAUSTIC_NN_L0_VEC4(0);
    vec4 a1 = CAUSTIC_NN_L0_VEC4(1);
    vec4 a2 = CAUSTIC_NN_L0_VEC4(2);
    vec4 a3 = CAUSTIC_NN_L0_VEC4(3);

    vec4 c0 = CAUSTIC_NN_L1_VEC4(0, a0, a1, a2, a3) + a0;
    vec4 c1 = CAUSTIC_NN_L1_VEC4(1, a0, a1, a2, a3) + a1;
    vec4 c2 = CAUSTIC_NN_L1_VEC4(2, a0, a1, a2, a3) + a2;
    vec4 c3 = CAUSTIC_NN_L1_VEC4(3, a0, a1, a2, a3) + a3;

    vec4 ob = causticNnUnpackBias4(causticNn.b2[0], 0);
    vec4 raw = vec4(
        CAUSTIC_NN_DOT_H16(causticNn.W2, 0, c0, c1, c2, c3) + ob.x,
        CAUSTIC_NN_DOT_H16(causticNn.W2, 1, c0, c1, c2, c3) + ob.y,
        CAUSTIC_NN_DOT_H16(causticNn.W2, 2, c0, c1, c2, c3) + ob.z,
        CAUSTIC_NN_DOT_H16(causticNn.W2, 3, c0, c1, c2, c3) + ob.w);

    outSharpW = 1.0 / (1.0 + exp(-clamp(raw.x, -18.0, 18.0)));
    outRidgeBoost = 1.40 / (1.0 + exp(-clamp(raw.y, -18.0, 18.0)));
    outTroughScale = 0.55 + 0.55 / (1.0 + exp(-clamp(raw.z, -18.0, 18.0)));
    outHdrScale = exp(clamp(raw.w, -0.45, 0.45));
}

#endif
