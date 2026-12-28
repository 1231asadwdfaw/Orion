// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef CLOUD_SR_MLP_COMMON_GLSL
#define CLOUD_SR_MLP_COMMON_GLSL

// ST-NCSR FP16-packed 32 -> 32 (SiLU) -> 32 (+res, SiLU) -> 10 MLP
// Spatiotemporal Neural Volumetric Cloud Super-Resolution & Reconstruction (4,896 B UBO, ZERO local arrays).
// Requires `srNn` UBO (CloudSrNeuralWeights) declared prior.

vec4 srSilu4(vec4 z)
{
    return z / (vec4(1.0) + exp(-clamp(z, vec4(-18.0), vec4(18.0))));
}

float srDotPack8(uvec4 pk, vec4 v0, vec4 v1)
{
    vec4 w0 = vec4(unpackHalf2x16(pk.x), unpackHalf2x16(pk.y));
    vec4 w1 = vec4(unpackHalf2x16(pk.z), unpackHalf2x16(pk.w));
    return dot(w0, v0) + dot(w1, v1);
}

vec4 srUnpackBias4(uvec4 pk, int halfSlot)
{
    return (halfSlot == 0)
        ? vec4(unpackHalf2x16(pk.x), unpackHalf2x16(pk.y))
        : vec4(unpackHalf2x16(pk.z), unpackHalf2x16(pk.w));
}

#define SR_L0_ROW(r) ( \
    srDotPack8(srNn.W0[(r) * 4 + 0], in0, in1) + \
    srDotPack8(srNn.W0[(r) * 4 + 1], in2, in3) + \
    srDotPack8(srNn.W0[(r) * 4 + 2], in4, in5) + \
    srDotPack8(srNn.W0[(r) * 4 + 3], in6, in7))

#define SR_L0_VEC4(g) srSilu4(vec4( \
    SR_L0_ROW((g) * 4 + 0), SR_L0_ROW((g) * 4 + 1), SR_L0_ROW((g) * 4 + 2), SR_L0_ROW((g) * 4 + 3)) + \
    srUnpackBias4(srNn.b0[(g) >> 1], (g) & 1))

#define SR_DOT_H32(W, r, h0, h1, h2, h3, h4, h5, h6, h7) ( \
    srDotPack8(W[(r) * 4 + 0], h0, h1) + srDotPack8(W[(r) * 4 + 1], h2, h3) + \
    srDotPack8(W[(r) * 4 + 2], h4, h5) + srDotPack8(W[(r) * 4 + 3], h6, h7))

#define SR_L1_VEC4(g, h0, h1, h2, h3, h4, h5, h6, h7) srSilu4(vec4( \
    SR_DOT_H32(srNn.W1, (g) * 4 + 0, h0, h1, h2, h3, h4, h5, h6, h7), \
    SR_DOT_H32(srNn.W1, (g) * 4 + 1, h0, h1, h2, h3, h4, h5, h6, h7), \
    SR_DOT_H32(srNn.W1, (g) * 4 + 2, h0, h1, h2, h3, h4, h5, h6, h7), \
    SR_DOT_H32(srNn.W1, (g) * 4 + 3, h0, h1, h2, h3, h4, h5, h6, h7)) + \
    srUnpackBias4(srNn.b1[(g) >> 1], (g) & 1))

void evalCloudStSrMLP10(
    vec4 in0, vec4 in1, vec4 in2, vec4 in3, vec4 in4, vec4 in5, vec4 in6, vec4 in7,
    out vec4 out0, out vec4 out1, out vec2 out2)
{
    vec4 a0 = SR_L0_VEC4(0);
    vec4 a1 = SR_L0_VEC4(1);
    vec4 a2 = SR_L0_VEC4(2);
    vec4 a3 = SR_L0_VEC4(3);
    vec4 a4 = SR_L0_VEC4(4);
    vec4 a5 = SR_L0_VEC4(5);
    vec4 a6 = SR_L0_VEC4(6);
    vec4 a7 = SR_L0_VEC4(7);

    vec4 c0 = SR_L1_VEC4(0, a0, a1, a2, a3, a4, a5, a6, a7) + a0;
    vec4 c1 = SR_L1_VEC4(1, a0, a1, a2, a3, a4, a5, a6, a7) + a1;
    vec4 c2 = SR_L1_VEC4(2, a0, a1, a2, a3, a4, a5, a6, a7) + a2;
    vec4 c3 = SR_L1_VEC4(3, a0, a1, a2, a3, a4, a5, a6, a7) + a3;
    vec4 c4 = SR_L1_VEC4(4, a0, a1, a2, a3, a4, a5, a6, a7) + a4;
    vec4 c5 = SR_L1_VEC4(5, a0, a1, a2, a3, a4, a5, a6, a7) + a5;
    vec4 c6 = SR_L1_VEC4(6, a0, a1, a2, a3, a4, a5, a6, a7) + a6;
    vec4 c7 = SR_L1_VEC4(7, a0, a1, a2, a3, a4, a5, a6, a7) + a7;

    vec4 ob0 = srUnpackBias4(srNn.b2[0], 0);
    vec4 ob1 = srUnpackBias4(srNn.b2[0], 1);
    vec4 ob2 = srUnpackBias4(srNn.b2[1], 0);

    out0 = vec4(
        SR_DOT_H32(srNn.W2, 0, c0, c1, c2, c3, c4, c5, c6, c7) + ob0.x,
        SR_DOT_H32(srNn.W2, 1, c0, c1, c2, c3, c4, c5, c6, c7) + ob0.y,
        SR_DOT_H32(srNn.W2, 2, c0, c1, c2, c3, c4, c5, c6, c7) + ob0.z,
        SR_DOT_H32(srNn.W2, 3, c0, c1, c2, c3, c4, c5, c6, c7) + ob0.w);

    out1 = vec4(
        SR_DOT_H32(srNn.W2, 4, c0, c1, c2, c3, c4, c5, c6, c7) + ob1.x,
        SR_DOT_H32(srNn.W2, 5, c0, c1, c2, c3, c4, c5, c6, c7) + ob1.y,
        SR_DOT_H32(srNn.W2, 6, c0, c1, c2, c3, c4, c5, c6, c7) + ob1.z,
        SR_DOT_H32(srNn.W2, 7, c0, c1, c2, c3, c4, c5, c6, c7) + ob1.w);

    out2 = vec2(
        SR_DOT_H32(srNn.W2, 8, c0, c1, c2, c3, c4, c5, c6, c7) + ob2.x,
        SR_DOT_H32(srNn.W2, 9, c0, c1, c2, c3, c4, c5, c6, c7) + ob2.y);
}

#endif
