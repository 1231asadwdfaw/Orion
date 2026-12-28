// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef LOD_NIGHT_NRC_COMMON_GLSL
#define LOD_NIGHT_NRC_COMMON_GLSL

// ============================================================================
// Orion Far-Field Night Urban Neural Radiance Cache (Night-NRC)
//
// Dedicated 100 KB online-trained world-space neural field supervised by BOTH:
//   1) Near-field true RT (rtOutputImage / albedo) => exact 1:1 physical exposure
//      and multi-bounce urban GI anchor (makes whiteout impossible);
//   2) Far-field hardware-shadowed ReSTIR rays (farLodTlas + nearVanillaTlas)
//      => true building shadows & true 3D light colors across 4 km metropolis.
//
// Parameter layout (25,688 floats = ~100.3 KB):
//   [0     ..   383] : W0 (24 x 16 = 384)
//   [384   ..   407] : b0 (24)
//   [408   ..   983] : W1 (24 x 24 = 576)
//   [984   ..  1007] : b1 (24)
//   [1008  ..  1103] : W2 (4  x 24 = 96)
//   [1104  ..  1107] : b2 (4)
//   [1108  ..  1111] : pad (4)
//   [1112  ..  9303] : Hash L0 (4096 x 2 = 8,192, cell = 8 m)
//   [9304  .. 17495] : Hash L1 (4096 x 2 = 8,192, cell = 24 m)
//   [17496 .. 25687] : Hash L2 (4096 x 2 = 8,192, cell = 96 m)
//
// Strictly ZERO local arrays (fnArr=0, prArr=0).
// ============================================================================

#define NIGHT_NRC_MLP_PARAMS       1112u
#define NIGHT_NRC_HASH_SLOTS       4096u
#define NIGHT_NRC_HASH_L0_BASE     1112u
#define NIGHT_NRC_HASH_L1_BASE     9304u
#define NIGHT_NRC_HASH_L2_BASE     17496u
#define NIGHT_NRC_TOTAL_PARAMS     25688u
#define NIGHT_NRC_GRAD_SCALE       8192.0
#define NIGHT_NRC_LOG_FLOOR        (-6.0)
#define NIGHT_NRC_LOG_CEIL         (1.15)
#define NIGHT_NRC_EXP_FLOOR        (0.002478752)

#ifdef NIGHT_NRC_NEED_EVAL

#ifdef NIGHT_NRC_USE_SHARED_MLP
shared float s_nightMlpW[NIGHT_NRC_MLP_PARAMS];
#define NIGHT_NRC_MLP_READ(idx) s_nightMlpW[(idx)]
#else
#define NIGHT_NRC_MLP_READ(idx) nightWeights.w[(idx)]
#endif

uint nightNrcHashSlot(ivec3 c, uint salt)
{
    uint h = (uint(c.x) * 73856093u) ^ (uint(c.y) * 19349663u) ^ (uint(c.z) * 83492791u) ^ salt;
    h ^= h >> 16u;
    h *= 0x7feb352du;
    h ^= h >> 15u;
    return h & (NIGHT_NRC_HASH_SLOTS - 1u);
}

vec2 nightNrcSampleHashLevel(vec3 worldPos, float invCellSize, uint tableBase, uint salt)
{
    vec3 p = worldPos * invCellSize;
    ivec3 b = ivec3(floor(p));
    vec3 f = clamp(p - vec3(b), vec3(0.0), vec3(1.0));
    vec2 sum = vec2(0.0);
    for (int dz = 0; dz <= 1; ++dz)
    {
        float wz = (dz == 0) ? (1.0 - f.z) : f.z;
        for (int dy = 0; dy <= 1; ++dy)
        {
            float wyz = wz * ((dy == 0) ? (1.0 - f.y) : f.y);
            for (int dx = 0; dx <= 1; ++dx)
            {
                float w = wyz * ((dx == 0) ? (1.0 - f.x) : f.x);
                uint idx = tableBase + nightNrcHashSlot(b + ivec3(dx, dy, dz), salt) * 2u;
                sum += vec2(NIGHT_NRC_HASH_BUF.w[idx], NIGHT_NRC_HASH_BUF.w[idx + 1u]) * w;
            }
        }
    }
    return clamp(sum, vec2(-1.5), vec2(1.5));
}

void nightNrcBuildFeatures(
    vec3 worldPos,
    vec3 N,
    float auxHint,
    float isGlass,
    out vec4 x0,
    out vec4 x1,
    out vec4 x2,
    out vec4 x3)
{
    vec2 h0 = nightNrcSampleHashLevel(worldPos, 1.0 / 8.0,  NIGHT_NRC_HASH_L0_BASE, 0x13579bdfu);
    vec2 h1 = nightNrcSampleHashLevel(worldPos, 1.0 / 24.0, NIGHT_NRC_HASH_L1_BASE, 0x2468ace1u);
    vec2 h2 = nightNrcSampleHashLevel(worldPos, 1.0 / 96.0, NIGHT_NRC_HASH_L2_BASE, 0x9e3779b9u);

    x0 = vec4(N, clamp(auxHint, 0.0, 1.0));
    x1 = vec4(clamp((worldPos.y - 63.0) * (1.0 / 128.0), -1.0, 2.5), isGlass, h0.x, h0.y);
    x2 = vec4(h1.x, h1.y, h2.x, h2.y);
    x3 = vec4(
        sin(worldPos.x * 0.012),
        cos(worldPos.x * 0.012),
        sin(worldPos.z * 0.012),
        cos(worldPos.z * 0.012));
}

float nightNrcDotW0(uint row, vec4 x0, vec4 x1, vec4 x2, vec4 x3)
{
    uint b = row * 16u;
    float s = dot(vec4(NIGHT_NRC_MLP_READ(b +  0u), NIGHT_NRC_MLP_READ(b +  1u), NIGHT_NRC_MLP_READ(b +  2u), NIGHT_NRC_MLP_READ(b +  3u)), x0)
            + dot(vec4(NIGHT_NRC_MLP_READ(b +  4u), NIGHT_NRC_MLP_READ(b +  5u), NIGHT_NRC_MLP_READ(b +  6u), NIGHT_NRC_MLP_READ(b +  7u)), x1)
            + dot(vec4(NIGHT_NRC_MLP_READ(b +  8u), NIGHT_NRC_MLP_READ(b +  9u), NIGHT_NRC_MLP_READ(b + 10u), NIGHT_NRC_MLP_READ(b + 11u)), x2)
            + dot(vec4(NIGHT_NRC_MLP_READ(b + 12u), NIGHT_NRC_MLP_READ(b + 13u), NIGHT_NRC_MLP_READ(b + 14u), NIGHT_NRC_MLP_READ(b + 15u)), x3);
    return s + NIGHT_NRC_MLP_READ(384u + row);
}

float nightNrcDotW1(uint row, vec4 h0, vec4 h1, vec4 h2, vec4 h3, vec4 h4, vec4 h5)
{
    uint b = 408u + row * 24u;
    float s = dot(vec4(NIGHT_NRC_MLP_READ(b +  0u), NIGHT_NRC_MLP_READ(b +  1u), NIGHT_NRC_MLP_READ(b +  2u), NIGHT_NRC_MLP_READ(b +  3u)), h0)
            + dot(vec4(NIGHT_NRC_MLP_READ(b +  4u), NIGHT_NRC_MLP_READ(b +  5u), NIGHT_NRC_MLP_READ(b +  6u), NIGHT_NRC_MLP_READ(b +  7u)), h1)
            + dot(vec4(NIGHT_NRC_MLP_READ(b +  8u), NIGHT_NRC_MLP_READ(b +  9u), NIGHT_NRC_MLP_READ(b + 10u), NIGHT_NRC_MLP_READ(b + 11u)), h2)
            + dot(vec4(NIGHT_NRC_MLP_READ(b + 12u), NIGHT_NRC_MLP_READ(b + 13u), NIGHT_NRC_MLP_READ(b + 14u), NIGHT_NRC_MLP_READ(b + 15u)), h3)
            + dot(vec4(NIGHT_NRC_MLP_READ(b + 16u), NIGHT_NRC_MLP_READ(b + 17u), NIGHT_NRC_MLP_READ(b + 18u), NIGHT_NRC_MLP_READ(b + 19u)), h4)
            + dot(vec4(NIGHT_NRC_MLP_READ(b + 20u), NIGHT_NRC_MLP_READ(b + 21u), NIGHT_NRC_MLP_READ(b + 22u), NIGHT_NRC_MLP_READ(b + 23u)), h5);
    return s + NIGHT_NRC_MLP_READ(984u + row);
}

float nightNrcDotW2(uint row, vec4 h0, vec4 h1, vec4 h2, vec4 h3, vec4 h4, vec4 h5)
{
    uint b = 1008u + row * 24u;
    float s = dot(vec4(NIGHT_NRC_MLP_READ(b +  0u), NIGHT_NRC_MLP_READ(b +  1u), NIGHT_NRC_MLP_READ(b +  2u), NIGHT_NRC_MLP_READ(b +  3u)), h0)
            + dot(vec4(NIGHT_NRC_MLP_READ(b +  4u), NIGHT_NRC_MLP_READ(b +  5u), NIGHT_NRC_MLP_READ(b +  6u), NIGHT_NRC_MLP_READ(b +  7u)), h1)
            + dot(vec4(NIGHT_NRC_MLP_READ(b +  8u), NIGHT_NRC_MLP_READ(b +  9u), NIGHT_NRC_MLP_READ(b + 10u), NIGHT_NRC_MLP_READ(b + 11u)), h2)
            + dot(vec4(NIGHT_NRC_MLP_READ(b + 12u), NIGHT_NRC_MLP_READ(b + 13u), NIGHT_NRC_MLP_READ(b + 14u), NIGHT_NRC_MLP_READ(b + 15u)), h3)
            + dot(vec4(NIGHT_NRC_MLP_READ(b + 16u), NIGHT_NRC_MLP_READ(b + 17u), NIGHT_NRC_MLP_READ(b + 18u), NIGHT_NRC_MLP_READ(b + 19u)), h4)
            + dot(vec4(NIGHT_NRC_MLP_READ(b + 20u), NIGHT_NRC_MLP_READ(b + 21u), NIGHT_NRC_MLP_READ(b + 22u), NIGHT_NRC_MLP_READ(b + 23u)), h5);
    return s + NIGHT_NRC_MLP_READ(1104u + row);
}

vec4 nightNrcSiLU(vec4 z)
{
    return z / (vec4(1.0) + exp(-clamp(z, vec4(-14.0), vec4(14.0))));
}

vec4 nightNrcDSiLU(vec4 z)
{
    vec4 sig = vec4(1.0) / (vec4(1.0) + exp(-clamp(z, vec4(-14.0), vec4(14.0))));
    return sig * (vec4(1.0) + z * (vec4(1.0) - sig));
}

void nightNrcForwardFull(
    vec4 x0, vec4 x1, vec4 x2, vec4 x3,
    out vec4 z0_0, out vec4 z0_1, out vec4 z0_2, out vec4 z0_3, out vec4 z0_4, out vec4 z0_5,
    out vec4 h0_0, out vec4 h0_1, out vec4 h0_2, out vec4 h0_3, out vec4 h0_4, out vec4 h0_5,
    out vec4 z1_0, out vec4 z1_1, out vec4 z1_2, out vec4 z1_3, out vec4 z1_4, out vec4 z1_5,
    out vec4 h1_0, out vec4 h1_1, out vec4 h1_2, out vec4 h1_3, out vec4 h1_4, out vec4 h1_5,
    out vec4 z2)
{
    z0_0 = vec4(nightNrcDotW0( 0u, x0, x1, x2, x3), nightNrcDotW0( 1u, x0, x1, x2, x3), nightNrcDotW0( 2u, x0, x1, x2, x3), nightNrcDotW0( 3u, x0, x1, x2, x3));
    z0_1 = vec4(nightNrcDotW0( 4u, x0, x1, x2, x3), nightNrcDotW0( 5u, x0, x1, x2, x3), nightNrcDotW0( 6u, x0, x1, x2, x3), nightNrcDotW0( 7u, x0, x1, x2, x3));
    z0_2 = vec4(nightNrcDotW0( 8u, x0, x1, x2, x3), nightNrcDotW0( 9u, x0, x1, x2, x3), nightNrcDotW0(10u, x0, x1, x2, x3), nightNrcDotW0(11u, x0, x1, x2, x3));
    z0_3 = vec4(nightNrcDotW0(12u, x0, x1, x2, x3), nightNrcDotW0(13u, x0, x1, x2, x3), nightNrcDotW0(14u, x0, x1, x2, x3), nightNrcDotW0(15u, x0, x1, x2, x3));
    z0_4 = vec4(nightNrcDotW0(16u, x0, x1, x2, x3), nightNrcDotW0(17u, x0, x1, x2, x3), nightNrcDotW0(18u, x0, x1, x2, x3), nightNrcDotW0(19u, x0, x1, x2, x3));
    z0_5 = vec4(nightNrcDotW0(20u, x0, x1, x2, x3), nightNrcDotW0(21u, x0, x1, x2, x3), nightNrcDotW0(22u, x0, x1, x2, x3), nightNrcDotW0(23u, x0, x1, x2, x3));

    h0_0 = nightNrcSiLU(z0_0);
    h0_1 = nightNrcSiLU(z0_1);
    h0_2 = nightNrcSiLU(z0_2);
    h0_3 = nightNrcSiLU(z0_3);
    h0_4 = nightNrcSiLU(z0_4);
    h0_5 = nightNrcSiLU(z0_5);

    z1_0 = vec4(nightNrcDotW1( 0u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), nightNrcDotW1( 1u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), nightNrcDotW1( 2u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), nightNrcDotW1( 3u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5));
    z1_1 = vec4(nightNrcDotW1( 4u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), nightNrcDotW1( 5u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), nightNrcDotW1( 6u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), nightNrcDotW1( 7u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5));
    z1_2 = vec4(nightNrcDotW1( 8u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), nightNrcDotW1( 9u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), nightNrcDotW1(10u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), nightNrcDotW1(11u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5));
    z1_3 = vec4(nightNrcDotW1(12u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), nightNrcDotW1(13u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), nightNrcDotW1(14u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), nightNrcDotW1(15u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5));
    z1_4 = vec4(nightNrcDotW1(16u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), nightNrcDotW1(17u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), nightNrcDotW1(18u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), nightNrcDotW1(19u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5));
    z1_5 = vec4(nightNrcDotW1(20u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), nightNrcDotW1(21u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), nightNrcDotW1(22u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5), nightNrcDotW1(23u, h0_0, h0_1, h0_2, h0_3, h0_4, h0_5));

    h1_0 = nightNrcSiLU(z1_0) + h0_0;
    h1_1 = nightNrcSiLU(z1_1) + h0_1;
    h1_2 = nightNrcSiLU(z1_2) + h0_2;
    h1_3 = nightNrcSiLU(z1_3) + h0_3;
    h1_4 = nightNrcSiLU(z1_4) + h0_4;
    h1_5 = nightNrcSiLU(z1_5) + h0_5;

    z2 = vec4(
        nightNrcDotW2(0u, h1_0, h1_1, h1_2, h1_3, h1_4, h1_5),
        nightNrcDotW2(1u, h1_0, h1_1, h1_2, h1_3, h1_4, h1_5),
        nightNrcDotW2(2u, h1_0, h1_1, h1_2, h1_3, h1_4, h1_5),
        nightNrcDotW2(3u, h1_0, h1_1, h1_2, h1_3, h1_4, h1_5));
}

vec3 nightNrcDecodeIrradiance(vec3 zLog)
{
    vec3 c = clamp(zLog, vec3(NIGHT_NRC_LOG_FLOOR), vec3(NIGHT_NRC_LOG_CEIL));
    return max(exp(c) - vec3(NIGHT_NRC_EXP_FLOOR), vec3(0.0));
}

vec3 nightNrcInferIrradiance(vec3 worldPos, vec3 N, float auxHint, float isGlass)
{
    vec4 x0, x1, x2, x3;
    nightNrcBuildFeatures(worldPos, N, auxHint, isGlass, x0, x1, x2, x3);
    vec4 z0_0, z0_1, z0_2, z0_3, z0_4, z0_5;
    vec4 h0_0, h0_1, h0_2, h0_3, h0_4, h0_5;
    vec4 z1_0, z1_1, z1_2, z1_3, z1_4, z1_5;
    vec4 h1_0, h1_1, h1_2, h1_3, h1_4, h1_5;
    vec4 z2;
    nightNrcForwardFull(
        x0, x1, x2, x3,
        z0_0, z0_1, z0_2, z0_3, z0_4, z0_5,
        h0_0, h0_1, h0_2, h0_3, h0_4, h0_5,
        z1_0, z1_1, z1_2, z1_3, z1_4, z1_5,
        h1_0, h1_1, h1_2, h1_3, h1_4, h1_5,
        z2);
    return nightNrcDecodeIrradiance(z2.xyz);
}

#endif // NIGHT_NRC_NEED_EVAL

#endif // LOD_NIGHT_NRC_COMMON_GLSL
