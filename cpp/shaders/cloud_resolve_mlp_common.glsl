// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef CLOUD_RESOLVE_MLP_COMMON_GLSL
#define CLOUD_RESOLVE_MLP_COMMON_GLSL

// Neural Temporal Cloud Resolver MLP: 16 -> 24 (SiLU) -> 24 (+res, SiLU) -> 4 FP16 QAT (2,224 B UBO).
// Requires `resNn` UBO declared prior. ZERO local arrays (`funcArr=0`).

vec4 resSilu4(vec4 z)
{
    return z / (vec4(1.0) + exp(-clamp(z, vec4(-18.0), vec4(18.0))));
}

float resDotPack8(uvec4 pk, vec4 v0, vec4 v1)
{
    vec4 w0 = vec4(unpackHalf2x16(pk.x), unpackHalf2x16(pk.y));
    vec4 w1 = vec4(unpackHalf2x16(pk.z), unpackHalf2x16(pk.w));
    return dot(w0, v0) + dot(w1, v1);
}

vec4 resUnpackBias4(uvec4 pk, int halfSlot)
{
    return (halfSlot == 0)
        ? vec4(unpackHalf2x16(pk.x), unpackHalf2x16(pk.y))
        : vec4(unpackHalf2x16(pk.z), unpackHalf2x16(pk.w));
}

#define RES_L0_ROW(r) (resDotPack8(resNn.W0[(r) * 2 + 0], in0, in1) + resDotPack8(resNn.W0[(r) * 2 + 1], in2, in3))
#define RES_L0_VEC4(g) resSilu4(vec4(RES_L0_ROW((g)*4+0), RES_L0_ROW((g)*4+1), RES_L0_ROW((g)*4+2), RES_L0_ROW((g)*4+3)) + resUnpackBias4(resNn.b0[(g) >> 1], (g) & 1))

#define RES_DOT_H24(W, r, h0, h1, h2, h3, h4, h5) ( \
    resDotPack8(W[(r) * 3 + 0], h0, h1) + \
    resDotPack8(W[(r) * 3 + 1], h2, h3) + \
    resDotPack8(W[(r) * 3 + 2], h4, h5))

#define RES_L1_VEC4(g, h0, h1, h2, h3, h4, h5) resSilu4(vec4( \
    RES_DOT_H24(resNn.W1, (g)*4+0, h0, h1, h2, h3, h4, h5), \
    RES_DOT_H24(resNn.W1, (g)*4+1, h0, h1, h2, h3, h4, h5), \
    RES_DOT_H24(resNn.W1, (g)*4+2, h0, h1, h2, h3, h4, h5), \
    RES_DOT_H24(resNn.W1, (g)*4+3, h0, h1, h2, h3, h4, h5)) + resUnpackBias4(resNn.b1[(g) >> 1], (g) & 1))

vec4 evalCloudResolveMLP4(vec4 in0, vec4 in1, vec4 in2, vec4 in3)
{
    vec4 a0 = RES_L0_VEC4(0);
    vec4 a1 = RES_L0_VEC4(1);
    vec4 a2 = RES_L0_VEC4(2);
    vec4 a3 = RES_L0_VEC4(3);
    vec4 a4 = RES_L0_VEC4(4);
    vec4 a5 = RES_L0_VEC4(5);

    vec4 c0 = RES_L1_VEC4(0, a0, a1, a2, a3, a4, a5) + a0;
    vec4 c1 = RES_L1_VEC4(1, a0, a1, a2, a3, a4, a5) + a1;
    vec4 c2 = RES_L1_VEC4(2, a0, a1, a2, a3, a4, a5) + a2;
    vec4 c3 = RES_L1_VEC4(3, a0, a1, a2, a3, a4, a5) + a3;
    vec4 c4 = RES_L1_VEC4(4, a0, a1, a2, a3, a4, a5) + a4;
    vec4 c5 = RES_L1_VEC4(5, a0, a1, a2, a3, a4, a5) + a5;

    vec4 ob = vec4(unpackHalf2x16(resNn.b2.x), unpackHalf2x16(resNn.b2.y));
    return vec4(
        RES_DOT_H24(resNn.W2, 0, c0, c1, c2, c3, c4, c5) + ob.x,
        RES_DOT_H24(resNn.W2, 1, c0, c1, c2, c3, c4, c5) + ob.y,
        RES_DOT_H24(resNn.W2, 2, c0, c1, c2, c3, c4, c5) + ob.z,
        RES_DOT_H24(resNn.W2, 3, c0, c1, c2, c3, c4, c5) + ob.w);
}

#endif
