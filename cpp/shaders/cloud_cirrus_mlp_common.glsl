#ifndef CLOUD_CIRRUS_MLP_COMMON_GLSL
#define CLOUD_CIRRUS_MLP_COMMON_GLSL

// Neural High-Altitude Cirrus Radiative Transfer v1
// FP16-packed 16 -> 32 (SiLU) -> 32 (+res, SiLU) -> 8 MLP (3,728 B UBO, ZERO local arrays).
// Requires `cirrusNn` UBO (CloudCirrusNeuralWeights) declared prior.

vec4 cirrusSilu4(vec4 z)
{
    return z / (vec4(1.0) + exp(-clamp(z, vec4(-18.0), vec4(18.0))));
}

float cirrusDotPack8(uvec4 pk, vec4 v0, vec4 v1)
{
    vec4 w0 = vec4(unpackHalf2x16(pk.x), unpackHalf2x16(pk.y));
    vec4 w1 = vec4(unpackHalf2x16(pk.z), unpackHalf2x16(pk.w));
    return dot(w0, v0) + dot(w1, v1);
}

vec4 cirrusUnpackBias4(uvec4 pk, int halfSlot)
{
    return (halfSlot == 0)
        ? vec4(unpackHalf2x16(pk.x), unpackHalf2x16(pk.y))
        : vec4(unpackHalf2x16(pk.z), unpackHalf2x16(pk.w));
}

#define CIRRUS_L0_ROW(r) ( \
    cirrusDotPack8(cirrusNn.W0[(r) * 2 + 0], in0, in1) + \
    cirrusDotPack8(cirrusNn.W0[(r) * 2 + 1], in2, in3))

#define CIRRUS_L0_VEC4(g) cirrusSilu4(vec4( \
    CIRRUS_L0_ROW((g) * 4 + 0), CIRRUS_L0_ROW((g) * 4 + 1), \
    CIRRUS_L0_ROW((g) * 4 + 2), CIRRUS_L0_ROW((g) * 4 + 3)) + \
    cirrusUnpackBias4(cirrusNn.b0[(g) >> 1], (g) & 1))

#define CIRRUS_DOT_H32(W, r, h0, h1, h2, h3, h4, h5, h6, h7) ( \
    cirrusDotPack8(W[(r) * 4 + 0], h0, h1) + cirrusDotPack8(W[(r) * 4 + 1], h2, h3) + \
    cirrusDotPack8(W[(r) * 4 + 2], h4, h5) + cirrusDotPack8(W[(r) * 4 + 3], h6, h7))

#define CIRRUS_L1_VEC4(g, h0, h1, h2, h3, h4, h5, h6, h7) cirrusSilu4(vec4( \
    CIRRUS_DOT_H32(cirrusNn.W1, (g) * 4 + 0, h0, h1, h2, h3, h4, h5, h6, h7), \
    CIRRUS_DOT_H32(cirrusNn.W1, (g) * 4 + 1, h0, h1, h2, h3, h4, h5, h6, h7), \
    CIRRUS_DOT_H32(cirrusNn.W1, (g) * 4 + 2, h0, h1, h2, h3, h4, h5, h6, h7), \
    CIRRUS_DOT_H32(cirrusNn.W1, (g) * 4 + 3, h0, h1, h2, h3, h4, h5, h6, h7)) + \
    cirrusUnpackBias4(cirrusNn.b1[(g) >> 1], (g) & 1))

void evalCloudCirrusMLP8(
    vec4 in0, vec4 in1, vec4 in2, vec4 in3,
    out vec3 outDirectTint,
    out float outMsForward,
    out vec3 outAmbientTint,
    out float outGroundBounce)
{
    vec4 a0 = CIRRUS_L0_VEC4(0);
    vec4 a1 = CIRRUS_L0_VEC4(1);
    vec4 a2 = CIRRUS_L0_VEC4(2);
    vec4 a3 = CIRRUS_L0_VEC4(3);
    vec4 a4 = CIRRUS_L0_VEC4(4);
    vec4 a5 = CIRRUS_L0_VEC4(5);
    vec4 a6 = CIRRUS_L0_VEC4(6);
    vec4 a7 = CIRRUS_L0_VEC4(7);

    vec4 c0 = CIRRUS_L1_VEC4(0, a0, a1, a2, a3, a4, a5, a6, a7) + a0;
    vec4 c1 = CIRRUS_L1_VEC4(1, a0, a1, a2, a3, a4, a5, a6, a7) + a1;
    vec4 c2 = CIRRUS_L1_VEC4(2, a0, a1, a2, a3, a4, a5, a6, a7) + a2;
    vec4 c3 = CIRRUS_L1_VEC4(3, a0, a1, a2, a3, a4, a5, a6, a7) + a3;
    vec4 c4 = CIRRUS_L1_VEC4(4, a0, a1, a2, a3, a4, a5, a6, a7) + a4;
    vec4 c5 = CIRRUS_L1_VEC4(5, a0, a1, a2, a3, a4, a5, a6, a7) + a5;
    vec4 c6 = CIRRUS_L1_VEC4(6, a0, a1, a2, a3, a4, a5, a6, a7) + a6;
    vec4 c7 = CIRRUS_L1_VEC4(7, a0, a1, a2, a3, a4, a5, a6, a7) + a7;

    vec4 ob0 = cirrusUnpackBias4(cirrusNn.b2[0], 0);
    vec4 ob1 = cirrusUnpackBias4(cirrusNn.b2[0], 1);

    vec4 raw0 = vec4(
        CIRRUS_DOT_H32(cirrusNn.W2, 0, c0, c1, c2, c3, c4, c5, c6, c7) + ob0.x,
        CIRRUS_DOT_H32(cirrusNn.W2, 1, c0, c1, c2, c3, c4, c5, c6, c7) + ob0.y,
        CIRRUS_DOT_H32(cirrusNn.W2, 2, c0, c1, c2, c3, c4, c5, c6, c7) + ob0.z,
        CIRRUS_DOT_H32(cirrusNn.W2, 3, c0, c1, c2, c3, c4, c5, c6, c7) + ob0.w);

    vec4 raw1 = vec4(
        CIRRUS_DOT_H32(cirrusNn.W2, 4, c0, c1, c2, c3, c4, c5, c6, c7) + ob1.x,
        CIRRUS_DOT_H32(cirrusNn.W2, 5, c0, c1, c2, c3, c4, c5, c6, c7) + ob1.y,
        CIRRUS_DOT_H32(cirrusNn.W2, 6, c0, c1, c2, c3, c4, c5, c6, c7) + ob1.z,
        CIRRUS_DOT_H32(cirrusNn.W2, 7, c0, c1, c2, c3, c4, c5, c6, c7) + ob1.w);

    outDirectTint = exp(clamp(raw0.xyz, vec3(-1.4), vec3(0.95)));
    outMsForward = exp(clamp(raw0.w, -3.0, 0.90));
    outAmbientTint = exp(clamp(raw1.xyz, vec3(-1.4), vec3(0.75)));
    outGroundBounce = 0.50 / (1.0 + exp(-clamp(raw1.w, -18.0, 18.0)));
}

#endif
