// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef WATER_VOLUME_MLP_COMMON_GLSL
#define WATER_VOLUME_MLP_COMMON_GLSL

// Neural Water Volume Multi-Scattering 3D LUT MLP v1 (2026-12-06)
// FP16-packed 16 -> 32 (SiLU) -> 32 (+res, SiLU) -> 4 MLP (3,472 B UBO, ZERO local arrays).
// Requires `waterVolNn` UBO (WaterVolumeNeuralWeights) declared prior.

vec4 waterVolNnSilu4(vec4 z)
{
    return z / (vec4(1.0) + exp(-clamp(z, vec4(-18.0), vec4(18.0))));
}

vec4 waterVolNnSigmoid4(vec4 z)
{
    return vec4(1.0) / (vec4(1.0) + exp(-clamp(z, vec4(-18.0), vec4(18.0))));
}

float waterVolNnDotPack8(uvec4 pk, vec4 v0, vec4 v1)
{
    vec4 w0 = vec4(unpackHalf2x16(pk.x), unpackHalf2x16(pk.y));
    vec4 w1 = vec4(unpackHalf2x16(pk.z), unpackHalf2x16(pk.w));
    return dot(w0, v0) + dot(w1, v1);
}

vec4 waterVolNnUnpackBias4(uvec4 pk, int halfSlot)
{
    return (halfSlot == 0)
        ? vec4(unpackHalf2x16(pk.x), unpackHalf2x16(pk.y))
        : vec4(unpackHalf2x16(pk.z), unpackHalf2x16(pk.w));
}

#define WATER_VOL_NN_L0_ROW(r) ( \
    waterVolNnDotPack8(waterVolNn.W0[(r) * 2 + 0], in0, in1) + \
    waterVolNnDotPack8(waterVolNn.W0[(r) * 2 + 1], in2, in3))

#define WATER_VOL_NN_L0_VEC4(g) waterVolNnSilu4(vec4( \
    WATER_VOL_NN_L0_ROW((g) * 4 + 0), WATER_VOL_NN_L0_ROW((g) * 4 + 1), \
    WATER_VOL_NN_L0_ROW((g) * 4 + 2), WATER_VOL_NN_L0_ROW((g) * 4 + 3)) + \
    waterVolNnUnpackBias4(waterVolNn.b0[(g) >> 1], (g) & 1))

#define WATER_VOL_NN_DOT_H32(W, r, h0, h1, h2, h3, h4, h5, h6, h7) ( \
    waterVolNnDotPack8(W[(r) * 4 + 0], h0, h1) + waterVolNnDotPack8(W[(r) * 4 + 1], h2, h3) + \
    waterVolNnDotPack8(W[(r) * 4 + 2], h4, h5) + waterVolNnDotPack8(W[(r) * 4 + 3], h6, h7))

#define WATER_VOL_NN_L1_VEC4(g, h0, h1, h2, h3, h4, h5, h6, h7) waterVolNnSilu4(vec4( \
    WATER_VOL_NN_DOT_H32(waterVolNn.W1, (g) * 4 + 0, h0, h1, h2, h3, h4, h5, h6, h7), \
    WATER_VOL_NN_DOT_H32(waterVolNn.W1, (g) * 4 + 1, h0, h1, h2, h3, h4, h5, h6, h7), \
    WATER_VOL_NN_DOT_H32(waterVolNn.W1, (g) * 4 + 2, h0, h1, h2, h3, h4, h5, h6, h7), \
    WATER_VOL_NN_DOT_H32(waterVolNn.W1, (g) * 4 + 3, h0, h1, h2, h3, h4, h5, h6, h7)) + \
    waterVolNnUnpackBias4(waterVolNn.b1[(g) >> 1], (g) & 1))

vec4 evalWaterVolumeMLP4(vec4 in0, vec4 in1, vec4 in2, vec4 in3)
{
    vec4 a0 = WATER_VOL_NN_L0_VEC4(0);
    vec4 a1 = WATER_VOL_NN_L0_VEC4(1);
    vec4 a2 = WATER_VOL_NN_L0_VEC4(2);
    vec4 a3 = WATER_VOL_NN_L0_VEC4(3);
    vec4 a4 = WATER_VOL_NN_L0_VEC4(4);
    vec4 a5 = WATER_VOL_NN_L0_VEC4(5);
    vec4 a6 = WATER_VOL_NN_L0_VEC4(6);
    vec4 a7 = WATER_VOL_NN_L0_VEC4(7);

    vec4 c0 = WATER_VOL_NN_L1_VEC4(0, a0, a1, a2, a3, a4, a5, a6, a7) + a0;
    vec4 c1 = WATER_VOL_NN_L1_VEC4(1, a0, a1, a2, a3, a4, a5, a6, a7) + a1;
    vec4 c2 = WATER_VOL_NN_L1_VEC4(2, a0, a1, a2, a3, a4, a5, a6, a7) + a2;
    vec4 c3 = WATER_VOL_NN_L1_VEC4(3, a0, a1, a2, a3, a4, a5, a6, a7) + a3;
    vec4 c4 = WATER_VOL_NN_L1_VEC4(4, a0, a1, a2, a3, a4, a5, a6, a7) + a4;
    vec4 c5 = WATER_VOL_NN_L1_VEC4(5, a0, a1, a2, a3, a4, a5, a6, a7) + a5;
    vec4 c6 = WATER_VOL_NN_L1_VEC4(6, a0, a1, a2, a3, a4, a5, a6, a7) + a6;
    vec4 c7 = WATER_VOL_NN_L1_VEC4(7, a0, a1, a2, a3, a4, a5, a6, a7) + a7;

    vec4 ob = waterVolNnUnpackBias4(waterVolNn.b2[0], 0);
    vec4 raw = vec4(
        WATER_VOL_NN_DOT_H32(waterVolNn.W2, 0, c0, c1, c2, c3, c4, c5, c6, c7) + ob.x,
        WATER_VOL_NN_DOT_H32(waterVolNn.W2, 1, c0, c1, c2, c3, c4, c5, c6, c7) + ob.y,
        WATER_VOL_NN_DOT_H32(waterVolNn.W2, 2, c0, c1, c2, c3, c4, c5, c6, c7) + ob.z,
        WATER_VOL_NN_DOT_H32(waterVolNn.W2, 3, c0, c1, c2, c3, c4, c5, c6, c7) + ob.w);

    vec4 sig = waterVolNnSigmoid4(raw);
    return vec4(
        vec3(0.85) + vec3(2.15) * sig.rgb,
        0.85 + 1.65 * sig.a);
}

#endif
