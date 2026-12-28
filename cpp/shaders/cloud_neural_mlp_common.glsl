// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef CLOUD_NEURAL_MLP_COMMON_GLSL
#define CLOUD_NEURAL_MLP_COMMON_GLSL

// v13 FP16-packed 24 -> 64 (SiLU) -> 64 (+res, SiLU) -> 7 (softplus[0..3], tanh[4..5], sigmoid[6]) MLP & 24-feature extractor.
// Requires `nn` UBO (CloudFroxelNeuralWeights) and `cloud_neural_core.glsl` included prior.
// ZERO local arrays (`funcArr=0`).

vec4 silu4(vec4 z)
{
    return z / (vec4(1.0) + exp(-clamp(z, vec4(-18.0), vec4(18.0))));
}

float softplus1(float z)
{
    if(z > 16.0) return z;
    if(z < -16.0) return exp(z);
    return log(1.0 + exp(z));
}

float tanh1(float z)
{
    return tanh(clamp(z, -8.0, 8.0));
}

float sigmoid1(float z)
{
    return 1.0 / (1.0 + exp(-clamp(z, -18.0, 18.0)));
}

float dotPack8(uvec4 pk, vec4 v0, vec4 v1)
{
    vec4 w0 = vec4(unpackHalf2x16(pk.x), unpackHalf2x16(pk.y));
    vec4 w1 = vec4(unpackHalf2x16(pk.z), unpackHalf2x16(pk.w));
    return dot(w0, v0) + dot(w1, v1);
}

vec4 unpackBias4(uvec4 pk, int halfSlot)
{
    return (halfSlot == 0)
        ? vec4(unpackHalf2x16(pk.x), unpackHalf2x16(pk.y))
        : vec4(unpackHalf2x16(pk.z), unpackHalf2x16(pk.w));
}

#define FRX_L0_ROW(r) (dotPack8(nn.W0[(r) * 3 + 0], in0, in1) + dotPack8(nn.W0[(r) * 3 + 1], in2, in3) + dotPack8(nn.W0[(r) * 3 + 2], in4, in5))
#define FRX_L0_VEC4(g) silu4(vec4(FRX_L0_ROW((g)*4+0), FRX_L0_ROW((g)*4+1), FRX_L0_ROW((g)*4+2), FRX_L0_ROW((g)*4+3)) + unpackBias4(nn.b0[(g) >> 1], (g) & 1))

#define FRX_DOT_H64(W, r, h0, h1, h2, h3, h4, h5, h6, h7, h8, h9, h10, h11, h12, h13, h14, h15) ( \
    dotPack8(W[(r) * 8 + 0], h0,  h1)  + dotPack8(W[(r) * 8 + 1], h2,  h3) + \
    dotPack8(W[(r) * 8 + 2], h4,  h5)  + dotPack8(W[(r) * 8 + 3], h6,  h7) + \
    dotPack8(W[(r) * 8 + 4], h8,  h9)  + dotPack8(W[(r) * 8 + 5], h10, h11) + \
    dotPack8(W[(r) * 8 + 6], h12, h13) + dotPack8(W[(r) * 8 + 7], h14, h15))

#define FRX_L1_VEC4(g, h0, h1, h2, h3, h4, h5, h6, h7, h8, h9, h10, h11, h12, h13, h14, h15) silu4(vec4( \
    FRX_DOT_H64(nn.W1, (g)*4+0, h0, h1, h2, h3, h4, h5, h6, h7, h8, h9, h10, h11, h12, h13, h14, h15), \
    FRX_DOT_H64(nn.W1, (g)*4+1, h0, h1, h2, h3, h4, h5, h6, h7, h8, h9, h10, h11, h12, h13, h14, h15), \
    FRX_DOT_H64(nn.W1, (g)*4+2, h0, h1, h2, h3, h4, h5, h6, h7, h8, h9, h10, h11, h12, h13, h14, h15), \
    FRX_DOT_H64(nn.W1, (g)*4+3, h0, h1, h2, h3, h4, h5, h6, h7, h8, h9, h10, h11, h12, h13, h14, h15)) + unpackBias4(nn.b1[(g) >> 1], (g) & 1))

void evalFroxelMLP7(vec4 in0, vec4 in1, vec4 in2, vec4 in3, vec4 in4, vec4 in5, out vec4 outPrimary, out vec3 outMeta)
{
    vec4 a0  = FRX_L0_VEC4(0);
    vec4 a1  = FRX_L0_VEC4(1);
    vec4 a2  = FRX_L0_VEC4(2);
    vec4 a3  = FRX_L0_VEC4(3);
    vec4 a4  = FRX_L0_VEC4(4);
    vec4 a5  = FRX_L0_VEC4(5);
    vec4 a6  = FRX_L0_VEC4(6);
    vec4 a7  = FRX_L0_VEC4(7);
    vec4 a8  = FRX_L0_VEC4(8);
    vec4 a9  = FRX_L0_VEC4(9);
    vec4 a10 = FRX_L0_VEC4(10);
    vec4 a11 = FRX_L0_VEC4(11);
    vec4 a12 = FRX_L0_VEC4(12);
    vec4 a13 = FRX_L0_VEC4(13);
    vec4 a14 = FRX_L0_VEC4(14);
    vec4 a15 = FRX_L0_VEC4(15);

    vec4 c0  = FRX_L1_VEC4(0,  a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15) + a0;
    vec4 c1  = FRX_L1_VEC4(1,  a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15) + a1;
    vec4 c2  = FRX_L1_VEC4(2,  a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15) + a2;
    vec4 c3  = FRX_L1_VEC4(3,  a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15) + a3;
    vec4 c4  = FRX_L1_VEC4(4,  a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15) + a4;
    vec4 c5  = FRX_L1_VEC4(5,  a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15) + a5;
    vec4 c6  = FRX_L1_VEC4(6,  a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15) + a6;
    vec4 c7  = FRX_L1_VEC4(7,  a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15) + a7;
    vec4 c8  = FRX_L1_VEC4(8,  a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15) + a8;
    vec4 c9  = FRX_L1_VEC4(9,  a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15) + a9;
    vec4 c10 = FRX_L1_VEC4(10, a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15) + a10;
    vec4 c11 = FRX_L1_VEC4(11, a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15) + a11;
    vec4 c12 = FRX_L1_VEC4(12, a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15) + a12;
    vec4 c13 = FRX_L1_VEC4(13, a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15) + a13;
    vec4 c14 = FRX_L1_VEC4(14, a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15) + a14;
    vec4 c15 = FRX_L1_VEC4(15, a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15) + a15;

    vec4 ob0 = vec4(unpackHalf2x16(nn.b2.x), unpackHalf2x16(nn.b2.y));
    vec4 ob1 = vec4(unpackHalf2x16(nn.b2.z), unpackHalf2x16(nn.b2.w));
    outPrimary = vec4(
        clamp(softplus1(FRX_DOT_H64(nn.W2, 0, c0, c1, c2, c3, c4, c5, c6, c7, c8, c9, c10, c11, c12, c13, c14, c15) + ob0.x), 0.0, 4.0),
        clamp(softplus1(FRX_DOT_H64(nn.W2, 1, c0, c1, c2, c3, c4, c5, c6, c7, c8, c9, c10, c11, c12, c13, c14, c15) + ob0.y), 0.0, 8.0),
        clamp(softplus1(FRX_DOT_H64(nn.W2, 2, c0, c1, c2, c3, c4, c5, c6, c7, c8, c9, c10, c11, c12, c13, c14, c15) + ob0.z), 0.0, 1.0),
        clamp(softplus1(FRX_DOT_H64(nn.W2, 3, c0, c1, c2, c3, c4, c5, c6, c7, c8, c9, c10, c11, c12, c13, c14, c15) + ob0.w), 0.0, 1.0));
    outMeta = vec3(
        clamp(tanh1(FRX_DOT_H64(nn.W2, 4, c0, c1, c2, c3, c4, c5, c6, c7, c8, c9, c10, c11, c12, c13, c14, c15) + ob1.x), -0.98, 0.98),
        clamp(tanh1(FRX_DOT_H64(nn.W2, 5, c0, c1, c2, c3, c4, c5, c6, c7, c8, c9, c10, c11, c12, c13, c14, c15) + ob1.y), -0.98, 0.98),
        clamp(sigmoid1(FRX_DOT_H64(nn.W2, 6, c0, c1, c2, c3, c4, c5, c6, c7, c8, c9, c10, c11, c12, c13, c14, c15) + ob1.z), 0.0, 1.0));
}

vec4 evalFroxelMLP(vec4 in0, vec4 in1, vec4 in2, vec4 in3, vec4 in4, vec4 in5)
{
    vec4 p;
    vec3 meta;
    evalFroxelMLP7(in0, in1, in2, in3, in4, in5, p, meta);
    return p;
}

void ncExtractNeuralFeatures(
    vec3 posAlt,
    float h01Raw,
    vec3 camAlt,
    vec3 lDir,
    float covLocal,
    NcCloudParams p,
    sampler2D cloudMapTex,
    sampler3D baseTex,
    sampler3D detailTex,
    out vec4 f0,
    out vec4 f1,
    out vec4 f2,
    out vec4 f3,
    out vec4 f4,
    out vec4 f5,
    out float outT1Far,
    out float outAlbedo,
    out float outIceFrac)
{
    float dh = 0.0;
    float d0 = ncSampleDensity(posAlt, camAlt, 1.4, true, p, cloudMapTex, baseTex, detailTex, dh);

    vec3 eL, eU, eS;
    ncSunBasis(lDir, eL, eU, eS);

    float sunNear = ncSampleDensity(posAlt + eL *   60.0, camAlt, 1.0, true, p, cloudMapTex, baseTex, detailTex, dh) * 140.0
                  + ncSampleDensity(posAlt + eL *  240.0, camAlt, 1.2, true, p, cloudMapTex, baseTex, detailTex, dh) * 260.0;
    float sunMid680  = ncSampleDensity(posAlt + eL *  680.0, camAlt, 1.5, true, p, cloudMapTex, baseTex, detailTex, dh) * 600.0;
    float d1400 = ncSampleDensity(posAlt + eL *  1400.0, camAlt, 1.8, true, p, cloudMapTex, baseTex, detailTex, dh);
    float d2800 = ncSampleDensity(posAlt + eL *  2800.0, camAlt, 2.0, true, p, cloudMapTex, baseTex, detailTex, dh);
    float d5200 = ncSampleDensity(posAlt + eL *  5200.0, camAlt, 2.2, true, p, cloudMapTex, baseTex, detailTex, dh);
    float d8800 = ncSampleDensity(posAlt + eL *  8800.0, camAlt, 2.4, true, p, cloudMapTex, baseTex, detailTex, dh);
    float d14500 = ncSampleDensity(posAlt + eL * 14500.0, camAlt, 2.6, true, p, cloudMapTex, baseTex, detailTex, dh);
    float s1400 = (d1400 / (1.0 + d1400 * 140.0)) * 1050.0;
    float s2800 = (d2800 / (1.0 + d2800 * 180.0)) * 1800.0;
    float s5200 = (d5200 / (1.0 + d5200 * 180.0)) * 2600.0;
    float s8800 = (d8800 / (1.0 + d8800 * 180.0)) * 3400.0;
    float s14500 = (d14500 / (1.0 + d14500 * 180.0)) * 4200.0;
    float sunMid1500 = s1400;
    float sunMid = sunMid680 + sunMid1500;
    float sunFar = s2800 + s5200 + s8800;
    float sunUltraFar = s14500;
    outT1Far = exp(-(sunMid1500 + sunFar * 0.85 + sunUltraFar * 0.40));

    float antiSunOD = ncSampleDensity(posAlt - eL * 280.0, camAlt, 1.0, true, p, cloudMapTex, baseTex, detailTex, dh) * 340.0
                    + ncSampleDensity(posAlt - eL * 720.0, camAlt, 1.2, true, p, cloudMapTex, baseTex, detailTex, dh) * 480.0;

    float upNear = ncSampleDensity(posAlt + eU * 220.0, camAlt, 1.0, true, p, cloudMapTex, baseTex, detailTex, dh) * 420.0;
    float upFar  = ncSampleDensity(posAlt + eU * 640.0, camAlt, 1.4, true, p, cloudMapTex, baseTex, detailTex, dh) * 680.0;
    float downOD = ncSampleDensity(posAlt - eU * 240.0, camAlt, 1.0, true, p, cloudMapTex, baseTex, detailTex, dh) * 420.0;
    vec3 diagDir = normalize(eL * 0.65 + eU * 0.76);
    float diagSunUp = ncSampleDensity(posAlt + diagDir * 320.0, camAlt, 1.0, true, p, cloudMapTex, baseTex, detailTex, dh) * 360.0;

    float sidePos    = ncSampleDensity(posAlt + eS * 120.0, camAlt, 1.0, true, p, cloudMapTex, baseTex, detailTex, dh) * 220.0
                     + ncSampleDensity(posAlt + eS * 360.0, camAlt, 1.2, true, p, cloudMapTex, baseTex, detailTex, dh) * 380.0;
    float sideNeg    = ncSampleDensity(posAlt - eS * 120.0, camAlt, 1.0, true, p, cloudMapTex, baseTex, detailTex, dh) * 220.0
                     + ncSampleDensity(posAlt - eS * 360.0, camAlt, 1.2, true, p, cloudMapTex, baseTex, detailTex, dh) * 380.0;
    float sidePosFar = ncSampleDensity(posAlt + eS * 760.0, camAlt, 1.4, true, p, cloudMapTex, baseTex, detailTex, dh) * 560.0;
    float sideNegFar = ncSampleDensity(posAlt - eS * 760.0, camAlt, 1.4, true, p, cloudMapTex, baseTex, detailTex, dh) * 560.0;
    float dUltraNear = ncSampleDensity(posAlt + eL *  35.0, camAlt, 1.0, true, p, cloudMapTex, baseTex, detailTex, dh);
    vec3 diagAntiDir = normalize(eU * 0.76 - eL * 0.65);
    float diagAntiSunUp = ncSampleDensity(posAlt + diagAntiDir * 320.0, camAlt, 1.0, true, p, cloudMapTex, baseTex, detailTex, dh) * 360.0;

    vec2 mapUv = (posAlt.xz - ncWindOffsetXZ(p.timeSec) - windDirXZ() * (clamp(h01Raw, 0.0, 1.0) * (260.0 * p.windShearMul))) / (NC_WEATHER_TILE * p.weatherScale) + 0.5;
    vec4 reg = ncEvalSkyRegimeWeights(mapUv, p.morphMode);
    ncComputePhysicalConditioning(clamp(h01Raw, 0.0, 1.0), p, reg, outAlbedo, outIceFrac);

    f0 = vec4(1.0 - exp(-d0 * 80.0), clamp(h01Raw, 0.0, 1.0), clamp(lDir.y, -0.2, 1.0), clamp(p.thickness / 3000.0, 0.35, 1.05));
    f1 = vec4(1.0 - exp(-sunNear * 0.35), 1.0 - exp(-sunMid * 0.18), 1.0 - exp(-sunFar * 0.06), 1.0 - exp(-antiSunOD * 0.22));
    f2 = vec4(1.0 - exp(-upNear * 0.30), 1.0 - exp(-upFar * 0.16), 1.0 - exp(-downOD * 0.30), 1.0 - exp(-diagSunUp * 0.25));
    f3 = vec4(1.0 - exp(-sidePos * 0.24), 1.0 - exp(-sideNeg * 0.24), 1.0 - exp(-(sidePosFar + sideNegFar) * 0.12), clamp(covLocal, 0.0, 1.0));
    f4 = vec4(f1.x - f1.w, f2.x - f2.z, f3.x - f3.y, 1.0 - exp(-dUltraNear * 90.0));
    f5 = vec4(clamp((outAlbedo - 0.80) / 0.20, 0.0, 1.0), clamp(outIceFrac, 0.0, 1.0), clamp(p.sigmaT / 0.045, 0.0, 1.5), 1.0 - exp(-diagAntiSunUp * 0.25));
}

#endif
