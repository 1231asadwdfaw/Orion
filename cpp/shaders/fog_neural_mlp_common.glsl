// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef FOG_NEURAL_MLP_COMMON_GLSL
#define FOG_NEURAL_MLP_COMMON_GLSL

// v4 FP16-packed 16 -> 32 (SiLU) -> 32 (+res, SiLU) -> 8
// Neural Volumetric Fog Multi-Scattering & 6-Stage ToD Spectral MLP (3,728 B UBO, ZERO local arrays).
// Requires `fogNn` UBO (FogNeuralWeights) declared prior.

vec4 fogSilu4(vec4 z)
{
    return z / (vec4(1.0) + exp(-clamp(z, vec4(-18.0), vec4(18.0))));
}

float fogSoftplus1(float z)
{
    if(z > 16.0) return z;
    if(z < -16.0) return exp(z);
    return log(1.0 + exp(z));
}

float fogDotPack8(uvec4 pk, vec4 v0, vec4 v1)
{
    vec4 w0 = vec4(unpackHalf2x16(pk.x), unpackHalf2x16(pk.y));
    vec4 w1 = vec4(unpackHalf2x16(pk.z), unpackHalf2x16(pk.w));
    return dot(w0, v0) + dot(w1, v1);
}

vec4 fogUnpackBias4(uvec4 pk, int halfSlot)
{
    return (halfSlot == 0)
        ? vec4(unpackHalf2x16(pk.x), unpackHalf2x16(pk.y))
        : vec4(unpackHalf2x16(pk.z), unpackHalf2x16(pk.w));
}

#define FOG_L0_ROW(r) (fogDotPack8(fogNn.W0[(r) * 2 + 0], in0, in1) + fogDotPack8(fogNn.W0[(r) * 2 + 1], in2, in3))
#define FOG_L0_VEC4(g) fogSilu4(vec4( \
    FOG_L0_ROW((g)*4+0), FOG_L0_ROW((g)*4+1), FOG_L0_ROW((g)*4+2), FOG_L0_ROW((g)*4+3)) + \
    fogUnpackBias4(fogNn.b0[(g) >> 1], (g) & 1))

#define FOG_DOT_H32(W, r, h0, h1, h2, h3, h4, h5, h6, h7) ( \
    fogDotPack8(W[(r) * 4 + 0], h0, h1) + fogDotPack8(W[(r) * 4 + 1], h2, h3) + \
    fogDotPack8(W[(r) * 4 + 2], h4, h5) + fogDotPack8(W[(r) * 4 + 3], h6, h7))

#define FOG_L1_VEC4(g, h0, h1, h2, h3, h4, h5, h6, h7) fogSilu4(vec4( \
    FOG_DOT_H32(fogNn.W1, (g)*4+0, h0, h1, h2, h3, h4, h5, h6, h7), \
    FOG_DOT_H32(fogNn.W1, (g)*4+1, h0, h1, h2, h3, h4, h5, h6, h7), \
    FOG_DOT_H32(fogNn.W1, (g)*4+2, h0, h1, h2, h3, h4, h5, h6, h7), \
    FOG_DOT_H32(fogNn.W1, (g)*4+3, h0, h1, h2, h3, h4, h5, h6, h7)) + \
    fogUnpackBias4(fogNn.b1[(g) >> 1], (g) & 1))

void evalFogMLP8(
    vec4 in0, vec4 in1, vec4 in2, vec4 in3,
    out vec4 outMs,
    out vec3 outSunTint,
    out float outAmbWarmCool)
{
    vec4 a0 = FOG_L0_VEC4(0);
    vec4 a1 = FOG_L0_VEC4(1);
    vec4 a2 = FOG_L0_VEC4(2);
    vec4 a3 = FOG_L0_VEC4(3);
    vec4 a4 = FOG_L0_VEC4(4);
    vec4 a5 = FOG_L0_VEC4(5);
    vec4 a6 = FOG_L0_VEC4(6);
    vec4 a7 = FOG_L0_VEC4(7);

    vec4 c0 = FOG_L1_VEC4(0, a0, a1, a2, a3, a4, a5, a6, a7) + a0;
    vec4 c1 = FOG_L1_VEC4(1, a0, a1, a2, a3, a4, a5, a6, a7) + a1;
    vec4 c2 = FOG_L1_VEC4(2, a0, a1, a2, a3, a4, a5, a6, a7) + a2;
    vec4 c3 = FOG_L1_VEC4(3, a0, a1, a2, a3, a4, a5, a6, a7) + a3;
    vec4 c4 = FOG_L1_VEC4(4, a0, a1, a2, a3, a4, a5, a6, a7) + a4;
    vec4 c5 = FOG_L1_VEC4(5, a0, a1, a2, a3, a4, a5, a6, a7) + a5;
    vec4 c6 = FOG_L1_VEC4(6, a0, a1, a2, a3, a4, a5, a6, a7) + a6;
    vec4 c7 = FOG_L1_VEC4(7, a0, a1, a2, a3, a4, a5, a6, a7) + a7;

    vec4 ob0 = fogUnpackBias4(fogNn.b2[0], 0);
    vec4 ob1 = fogUnpackBias4(fogNn.b2[0], 1);

    outMs = vec4(
        clamp(fogSoftplus1(FOG_DOT_H32(fogNn.W2, 0, c0, c1, c2, c3, c4, c5, c6, c7) + ob0.x), 0.0, 4.0),
        clamp(fogSoftplus1(FOG_DOT_H32(fogNn.W2, 1, c0, c1, c2, c3, c4, c5, c6, c7) + ob0.y), 0.0, 4.0),
        clamp(fogSoftplus1(FOG_DOT_H32(fogNn.W2, 2, c0, c1, c2, c3, c4, c5, c6, c7) + ob0.z), 0.0, 1.25),
        clamp(fogSoftplus1(FOG_DOT_H32(fogNn.W2, 3, c0, c1, c2, c3, c4, c5, c6, c7) + ob0.w), 0.0, 1.0));

    vec3 rawTint = vec3(
        FOG_DOT_H32(fogNn.W2, 4, c0, c1, c2, c3, c4, c5, c6, c7) + ob1.x,
        FOG_DOT_H32(fogNn.W2, 5, c0, c1, c2, c3, c4, c5, c6, c7) + ob1.y,
        FOG_DOT_H32(fogNn.W2, 6, c0, c1, c2, c3, c4, c5, c6, c7) + ob1.z);
    outSunTint = exp(clamp(rawTint, vec3(-1.2), vec3(0.95)));

    float rawWC = FOG_DOT_H32(fogNn.W2, 7, c0, c1, c2, c3, c4, c5, c6, c7) + ob1.w;
    outAmbWarmCool = 2.0 / (1.0 + exp(-clamp(rawWC, -18.0, 18.0))) - 1.0;
}

// 2026-12-25 (§148): Specialized tint-only MLP for fog_screen_apply far-LOD pixels:
// 1) Precomputes the 8 frame-uniform Layer-0 inputs + bias once per workgroup in shared memory;
// 2) Only unpacks the 8 varying Layer-0 weights per pixel (skips 50% of Layer-0 unpacks/FMAs);
// 3) Skips the 4 dead outMs output rows (W2 rows 0..3) and 4 softplus+exp calls.
// 100% mathematically identical to evalFogMLP8 for (outSunTint, outAmbWarmCool).
#define FOG_L0_PREBIAS_VEC4(g, u0, u1, u2, u3) (vec4( \
    fogDotPack8(fogNn.W0[((g)*4+0)*2+0], u0, u1) + fogDotPack8(fogNn.W0[((g)*4+0)*2+1], u2, u3), \
    fogDotPack8(fogNn.W0[((g)*4+1)*2+0], u0, u1) + fogDotPack8(fogNn.W0[((g)*4+1)*2+1], u2, u3), \
    fogDotPack8(fogNn.W0[((g)*4+2)*2+0], u0, u1) + fogDotPack8(fogNn.W0[((g)*4+2)*2+1], u2, u3), \
    fogDotPack8(fogNn.W0[((g)*4+3)*2+0], u0, u1) + fogDotPack8(fogNn.W0[((g)*4+3)*2+1], u2, u3)) + \
    fogUnpackBias4(fogNn.b0[(g) >> 1], (g) & 1))

float fogDotFarVaryingRow(int r, float v0x, float v0w, float v1y, vec4 v2, float v3w)
{
    const uvec4 pk0 = fogNn.W0[r * 2 + 0];
    const uvec4 pk1 = fogNn.W0[r * 2 + 1];
    const vec2 w0xy = unpackHalf2x16(pk0.x);
    const vec2 w0zw = unpackHalf2x16(pk0.y);
    const vec2 w1xy = unpackHalf2x16(pk0.z);
    const vec4 w2   = vec4(unpackHalf2x16(pk1.x), unpackHalf2x16(pk1.y));
    const vec2 w3zw = unpackHalf2x16(pk1.w);
    return w0xy.x * v0x + w0zw.y * v0w + w1xy.y * v1y + dot(w2, v2) + w3zw.y * v3w;
}

#define FOG_L0_VAR_VEC4(g, preB, v0x, v0w, v1y, v2, v3w) fogSilu4(vec4( \
    fogDotFarVaryingRow((g)*4+0, v0x, v0w, v1y, v2, v3w), \
    fogDotFarVaryingRow((g)*4+1, v0x, v0w, v1y, v2, v3w), \
    fogDotFarVaryingRow((g)*4+2, v0x, v0w, v1y, v2, v3w), \
    fogDotFarVaryingRow((g)*4+3, v0x, v0w, v1y, v2, v3w)) + (preB))

void evalFogMLP8FarTintPrebiased(
    float v0x, float v0w, float v1y, vec4 v2, float v3w,
    vec4 pb0, vec4 pb1, vec4 pb2, vec4 pb3,
    vec4 pb4, vec4 pb5, vec4 pb6, vec4 pb7,
    out vec3 outSunTint,
    out float outAmbWarmCool)
{
    vec4 a0 = FOG_L0_VAR_VEC4(0, pb0, v0x, v0w, v1y, v2, v3w);
    vec4 a1 = FOG_L0_VAR_VEC4(1, pb1, v0x, v0w, v1y, v2, v3w);
    vec4 a2 = FOG_L0_VAR_VEC4(2, pb2, v0x, v0w, v1y, v2, v3w);
    vec4 a3 = FOG_L0_VAR_VEC4(3, pb3, v0x, v0w, v1y, v2, v3w);
    vec4 a4 = FOG_L0_VAR_VEC4(4, pb4, v0x, v0w, v1y, v2, v3w);
    vec4 a5 = FOG_L0_VAR_VEC4(5, pb5, v0x, v0w, v1y, v2, v3w);
    vec4 a6 = FOG_L0_VAR_VEC4(6, pb6, v0x, v0w, v1y, v2, v3w);
    vec4 a7 = FOG_L0_VAR_VEC4(7, pb7, v0x, v0w, v1y, v2, v3w);

    vec4 c0 = FOG_L1_VEC4(0, a0, a1, a2, a3, a4, a5, a6, a7) + a0;
    vec4 c1 = FOG_L1_VEC4(1, a0, a1, a2, a3, a4, a5, a6, a7) + a1;
    vec4 c2 = FOG_L1_VEC4(2, a0, a1, a2, a3, a4, a5, a6, a7) + a2;
    vec4 c3 = FOG_L1_VEC4(3, a0, a1, a2, a3, a4, a5, a6, a7) + a3;
    vec4 c4 = FOG_L1_VEC4(4, a0, a1, a2, a3, a4, a5, a6, a7) + a4;
    vec4 c5 = FOG_L1_VEC4(5, a0, a1, a2, a3, a4, a5, a6, a7) + a5;
    vec4 c6 = FOG_L1_VEC4(6, a0, a1, a2, a3, a4, a5, a6, a7) + a6;
    vec4 c7 = FOG_L1_VEC4(7, a0, a1, a2, a3, a4, a5, a6, a7) + a7;

    vec4 ob1 = fogUnpackBias4(fogNn.b2[0], 1);
    vec3 rawTint = vec3(
        FOG_DOT_H32(fogNn.W2, 4, c0, c1, c2, c3, c4, c5, c6, c7) + ob1.x,
        FOG_DOT_H32(fogNn.W2, 5, c0, c1, c2, c3, c4, c5, c6, c7) + ob1.y,
        FOG_DOT_H32(fogNn.W2, 6, c0, c1, c2, c3, c4, c5, c6, c7) + ob1.z);
    outSunTint = exp(clamp(rawTint, vec3(-1.2), vec3(0.95)));

    float rawWC = FOG_DOT_H32(fogNn.W2, 7, c0, c1, c2, c3, c4, c5, c6, c7) + ob1.w;
    outAmbWarmCool = 2.0 / (1.0 + exp(-clamp(rawWC, -18.0, 18.0))) - 1.0;
}

#endif
