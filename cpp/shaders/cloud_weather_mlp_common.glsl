// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef CLOUD_WEATHER_MLP_COMMON_GLSL
#define CLOUD_WEATHER_MLP_COMMON_GLSL

// Neural Weather Map MLP: 16 -> 32 (SiLU) -> 32 (+res, SiLU) -> 3 (tanh) FP16 QAT (3,408 B UBO).
// Requires `wNn` UBO declared prior. ZERO local arrays (`funcArr=0`).

vec4 wSilu4(vec4 z)
{
    return z / (vec4(1.0) + exp(-clamp(z, vec4(-18.0), vec4(18.0))));
}

float wDotPack8(uvec4 pk, vec4 v0, vec4 v1)
{
    vec4 w0 = vec4(unpackHalf2x16(pk.x), unpackHalf2x16(pk.y));
    vec4 w1 = vec4(unpackHalf2x16(pk.z), unpackHalf2x16(pk.w));
    return dot(w0, v0) + dot(w1, v1);
}

vec4 wUnpackBias4(uvec4 pk, int halfSlot)
{
    return (halfSlot == 0)
        ? vec4(unpackHalf2x16(pk.x), unpackHalf2x16(pk.y))
        : vec4(unpackHalf2x16(pk.z), unpackHalf2x16(pk.w));
}

#define W_L0_ROW(r) (wDotPack8(wNn.W0[(r) * 2 + 0], in0, in1) + wDotPack8(wNn.W0[(r) * 2 + 1], in2, in3))
#define W_L0_VEC4(g) wSilu4(vec4(W_L0_ROW((g)*4+0), W_L0_ROW((g)*4+1), W_L0_ROW((g)*4+2), W_L0_ROW((g)*4+3)) + wUnpackBias4(wNn.b0[(g) >> 1], (g) & 1))

#define W_DOT_H32(W, r, h0, h1, h2, h3, h4, h5, h6, h7) ( \
    wDotPack8(W[(r) * 4 + 0], h0, h1) + wDotPack8(W[(r) * 4 + 1], h2, h3) + \
    wDotPack8(W[(r) * 4 + 2], h4, h5) + wDotPack8(W[(r) * 4 + 3], h6, h7))

#define W_L1_VEC4(g, h0, h1, h2, h3, h4, h5, h6, h7) wSilu4(vec4( \
    W_DOT_H32(wNn.W1, (g)*4+0, h0, h1, h2, h3, h4, h5, h6, h7), \
    W_DOT_H32(wNn.W1, (g)*4+1, h0, h1, h2, h3, h4, h5, h6, h7), \
    W_DOT_H32(wNn.W1, (g)*4+2, h0, h1, h2, h3, h4, h5, h6, h7), \
    W_DOT_H32(wNn.W1, (g)*4+3, h0, h1, h2, h3, h4, h5, h6, h7)) + wUnpackBias4(wNn.b1[(g) >> 1], (g) & 1))

vec3 evalWeatherMLP3(vec4 in0, vec4 in1, vec4 in2, vec4 in3)
{
    vec4 a0 = W_L0_VEC4(0);
    vec4 a1 = W_L0_VEC4(1);
    vec4 a2 = W_L0_VEC4(2);
    vec4 a3 = W_L0_VEC4(3);
    vec4 a4 = W_L0_VEC4(4);
    vec4 a5 = W_L0_VEC4(5);
    vec4 a6 = W_L0_VEC4(6);
    vec4 a7 = W_L0_VEC4(7);

    vec4 c0 = W_L1_VEC4(0, a0, a1, a2, a3, a4, a5, a6, a7) + a0;
    vec4 c1 = W_L1_VEC4(1, a0, a1, a2, a3, a4, a5, a6, a7) + a1;
    vec4 c2 = W_L1_VEC4(2, a0, a1, a2, a3, a4, a5, a6, a7) + a2;
    vec4 c3 = W_L1_VEC4(3, a0, a1, a2, a3, a4, a5, a6, a7) + a3;
    vec4 c4 = W_L1_VEC4(4, a0, a1, a2, a3, a4, a5, a6, a7) + a4;
    vec4 c5 = W_L1_VEC4(5, a0, a1, a2, a3, a4, a5, a6, a7) + a5;
    vec4 c6 = W_L1_VEC4(6, a0, a1, a2, a3, a4, a5, a6, a7) + a6;
    vec4 c7 = W_L1_VEC4(7, a0, a1, a2, a3, a4, a5, a6, a7) + a7;

    vec4 ob = vec4(unpackHalf2x16(wNn.b2.x), unpackHalf2x16(wNn.b2.y));
    return tanh(clamp(vec3(
        W_DOT_H32(wNn.W2, 0, c0, c1, c2, c3, c4, c5, c6, c7) + ob.x,
        W_DOT_H32(wNn.W2, 1, c0, c1, c2, c3, c4, c5, c6, c7) + ob.y,
        W_DOT_H32(wNn.W2, 2, c0, c1, c2, c3, c4, c5, c6, c7) + ob.z), vec3(-8.0), vec3(8.0)));
}

#endif
