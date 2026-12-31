// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// ============================================================================
// 2026-12-29 ReSTIR PT Enhanced (I3D 2026) Common Definitions
//
// Exact 64-byte cache-line aligned GiPathReservoir + symmetric Footprint
// reconnection shift + exact solid-angle Jacobian + OMM-safe rayQueryEXT
// visibility. Strictly zero function-scope local arrays (fnArr=0, prArr=0).
// ============================================================================
#ifndef ORION_RESTIR_PT_COMMON_GLSL
#define ORION_RESTIR_PT_COMMON_GLSL

const uint RESTIR_PT_FLAG_VALID         = 1u;
const uint RESTIR_PT_FLAG_IS_MISS       = 2u;
const uint RESTIR_PT_FLAG_RECONNECTABLE = 4u;
const uint RESTIR_PT_FLAG_SHARC_HIT     = 8u;

const float RESTIR_PT_PI     = 3.14159265359;
const float RESTIR_PT_INV_PI = 0.31830988618;
const float RESTIR_PT_GI_BOUNCE_TMAX = 256.0;
const uint  RESTIR_PT_OPAQUE_CULL_MASK = 0x04u; // Culls glass/water(0xfb), hand(0x20), localPlayer(0x02); keeps opaque + OMM leaves

// Exact 64-byte (std430, 16-byte aligned, 1 GPU L2 cache line) path reservoir.
// x2PosRel is stored in current-frame camera-relative coordinates (x2World - camPosWorld).
// In Temporal Pass, previous-frame x2PosRel is shifted by -u_deltaCamPos (CPU FP64 diff).
struct GiPathReservoir
{
    // d0 (16 B): Secondary vertex geometry
    //   xyz = floatBitsToUint(x2PosRel)  (unit direction w1 when FLAG_IS_MISS)
    //   w   = packSnorm2x16(ptOctEncode(n2))  (full 32-bit oct16 precision)
    uvec4 d0;

    // d1 (16 B): Outgoing radiance at x2 & full-FP32 weights (immune to dark-room FP16 FTZ)
    //   x = packHalf2x16(Lo_x2.rg)
    //   y = (packHalf2x16(vec2(Lo_x2.b, 0.0)) & 0xFFFFu)
    //     | (uint(round(clamp(cosTheta2_q, 0.0, 1.0) * 65535.0)) << 16u)
    //   z = floatBitsToUint(W)        (FP32 unbiased contribution weight, sr)
    //   w = floatBitsToUint(pHatSrc)  (FP32 source target PDF, radiance)
    uvec4 d1;

    // d2 (16 B): Lineage ID, source segment length, M, flags/rough2/age/frameTag
    //   x = pathId (32-bit lineage hash)
    //   y = floatBitsToUint(d_q)      (FP32 ||x2 - x1_q||, 0.0 on miss)
    //   z = floatBitsToUint(M)        (FP32 effective sample count)
    //   w = flags8 | (rough2_u8 << 8) | (age_u8 << 16) | (frameTag8 << 24)
    uvec4 d2;

    // d3 (16 B): Source primary hit quick-check metadata (avoids prev MatReuseSSBO read)
    //   x = packSnorm2x16(ptOctEncode(n1Src))
    //   y = floatBitsToUint(depth1Src)
    //   z = albedo1SrcPacked
    //   w = reserved / Phase 2 lobeId
    uvec4 d3;
};

layout(buffer_reference, std430, buffer_reference_align = 16) buffer GiPathReservoirBuf
{
    GiPathReservoir items[];
};

layout(buffer_reference, std430, buffer_reference_align = 4) buffer RestirPtDupBuf
{
    float vals[];
};

struct RestirPtSample
{
    vec3  x2PosRel;
    vec3  n2;
    vec3  loX2;
    float cosTheta2_q;
    float W;
    float pHatSrc;
    uint  pathId;
    float d_q;
    float M;
    uint  flags;
    uint  rough2_u8;
    uint  age_u8;
    uint  frameTag;
    vec3  n1Src;
    float depth1Src;
    uint  albedo1SrcPacked;
};

vec3 restirOctDecode(vec2 e)
{
    vec3 v = vec3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
    if(v.z < 0.0)
    {
        vec2 sgn = vec2(v.x >= 0.0 ? 1.0 : -1.0, v.y >= 0.0 ? 1.0 : -1.0);
        v.xy = (1.0 - abs(v.yx)) * sgn;
    }
    const float l = dot(v, v);
    return l > 1.0e-8 ? v * inversesqrt(l) : vec3(0.0, 1.0, 0.0);
}

vec2 restirOctEncode(vec3 n)
{
    vec3 v = n / max(abs(n.x) + abs(n.y) + abs(n.z), 1.0e-8);
    if(v.z < 0.0)
    {
        vec2 sgn = vec2(v.x >= 0.0 ? 1.0 : -1.0, v.y >= 0.0 ? 1.0 : -1.0);
        v.xy = (1.0 - abs(v.yx)) * sgn;
    }
    return clamp(v.xy, vec2(-1.0), vec2(1.0));
}

RestirPtSample restirEmptySample()
{
    RestirPtSample s;
    s.x2PosRel = vec3(0.0);
    s.n2 = vec3(0.0, 1.0, 0.0);
    s.loX2 = vec3(0.0);
    s.cosTheta2_q = 0.0;
    s.W = 0.0;
    s.pHatSrc = 0.0;
    s.pathId = 0u;
    s.d_q = 0.0;
    s.M = 0.0;
    s.flags = 0u;
    s.rough2_u8 = 255u;
    s.age_u8 = 0u;
    s.frameTag = 0u;
    s.n1Src = vec3(0.0, 1.0, 0.0);
    s.depth1Src = 0.0;
    s.albedo1SrcPacked = 0u;
    return s;
}

GiPathReservoir restirPackReservoir(RestirPtSample s)
{
    GiPathReservoir r;
    r.d0 = uvec4(
        floatBitsToUint(s.x2PosRel.x),
        floatBitsToUint(s.x2PosRel.y),
        floatBitsToUint(s.x2PosRel.z),
        packSnorm2x16(restirOctEncode(s.n2))
    );
    const vec3 loClamped = clamp(s.loX2, vec3(0.0), vec3(60000.0));
    const uint cos16 = uint(round(clamp(s.cosTheta2_q, 0.0, 1.0) * 65535.0)) & 0xFFFFu;
    const uint loB16 = packHalf2x16(vec2(loClamped.b, 0.0)) & 0xFFFFu;
    r.d1 = uvec4(
        packHalf2x16(loClamped.rg),
        loB16 | (cos16 << 16u),
        floatBitsToUint(max(s.W, 0.0)),
        floatBitsToUint(max(s.pHatSrc, 0.0))
    );
    r.d2 = uvec4(
        s.pathId,
        floatBitsToUint(max(s.d_q, 0.0)),
        floatBitsToUint(max(s.M, 0.0)),
        (s.flags & 0xFFu) |
        ((s.rough2_u8 & 0xFFu) << 8u) |
        ((s.age_u8 & 0xFFu) << 16u) |
        ((s.frameTag & 0xFFu) << 24u)
    );
    r.d3 = uvec4(
        packSnorm2x16(restirOctEncode(s.n1Src)),
        floatBitsToUint(max(s.depth1Src, 0.0)),
        s.albedo1SrcPacked,
        0u
    );
    return r;
}

RestirPtSample restirUnpackReservoir(GiPathReservoir r)
{
    RestirPtSample s;
    s.x2PosRel = vec3(
        uintBitsToFloat(r.d0.x),
        uintBitsToFloat(r.d0.y),
        uintBitsToFloat(r.d0.z)
    );
    s.n2 = restirOctDecode(unpackSnorm2x16(r.d0.w));
    const vec2 loRG = unpackHalf2x16(r.d1.x);
    const float loB = unpackHalf2x16(r.d1.y & 0xFFFFu).x;
    s.loX2 = max(vec3(loRG, loB), vec3(0.0));
    s.cosTheta2_q = float(r.d1.y >> 16u) * (1.0 / 65535.0);
    s.W = uintBitsToFloat(r.d1.z);
    s.pHatSrc = uintBitsToFloat(r.d1.w);
    if(!(s.W >= 0.0 && s.W < 1.0e8)) s.W = 0.0;
    if(!(s.pHatSrc >= 0.0 && s.pHatSrc < 1.0e8)) s.pHatSrc = 0.0;
    s.pathId = r.d2.x;
    s.d_q = uintBitsToFloat(r.d2.y);
    s.M = uintBitsToFloat(r.d2.z);
    if(!(s.d_q >= 0.0 && s.d_q < 1.0e6)) s.d_q = 0.0;
    if(!(s.M >= 0.0 && s.M < 1.0e4)) s.M = 0.0;
    s.flags = r.d2.w & 0xFFu;
    s.rough2_u8 = (r.d2.w >> 8u) & 0xFFu;
    s.age_u8 = (r.d2.w >> 16u) & 0xFFu;
    s.frameTag = (r.d2.w >> 24u) & 0xFFu;
    s.n1Src = restirOctDecode(unpackSnorm2x16(r.d3.x));
    s.depth1Src = uintBitsToFloat(r.d3.y);
    s.albedo1SrcPacked = r.d3.z;
    return s;
}

float restirBlueNoiseIGN(ivec2 px, uint frameIdx, uint channel)
{
    const float f = float(frameIdx & 63u);
    const vec2 p = vec2(px) + vec2(float(channel) * 13.0, float(channel) * 29.0) +
        vec2(5.588238 * f, 4.218439 * f);
    return fract(52.9829189 * fract(0.06711056 * p.x + 0.00583715 * p.y));
}

// 20-24m blue-noise hard boundary between near/mid ReSTIR PT and far Voxel-SHaRC.
bool restirPtInBand(ivec2 px, float primaryHitDist, uint frameIdx)
{
    if(primaryHitDist <= 20.0) return true;
    if(primaryHitDist > 24.0) return false;
    const float bn = restirBlueNoiseIGN(px, frameIdx, 3u);
    return primaryHitDist <= (20.0 + 4.0 * bn);
}

uint restirPcgHash(inout uint state)
{
    state = state * 747796405u + 2891336453u;
    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

float restirRand01(inout uint state)
{
    return float(restirPcgHash(state) >> 8u) * (1.0 / 16777216.0);
}

float restirLuma(vec3 c)
{
    return dot(max(c, vec3(0.0)), vec3(0.2126, 0.7152, 0.0722));
}

// Target PDF in solid-angle measure at receiver (diffuseColor = (1-F)*(1-metallic)*albedo).
float restirEvalTargetPdf(vec3 diffuseColorDst, vec3 n1Dst, vec3 x1DstRel, RestirPtSample srcRes)
{
    vec3 w1Dst;
    if((srcRes.flags & RESTIR_PT_FLAG_IS_MISS) != 0u)
    {
        w1Dst = srcRes.x2PosRel;
    }
    else
    {
        vec3 toX2 = srcRes.x2PosRel - x1DstRel;
        float lenSq = dot(toX2, toX2);
        if(lenSq <= 1.0e-10) return 0.0;
        w1Dst = toX2 * inversesqrt(lenSq);
    }
    const float cos1 = max(dot(n1Dst, w1Dst), 0.0);
    if(cos1 <= 1.0e-5) return 0.0;
    const vec3 contrib = (diffuseColorDst * RESTIR_PT_INV_PI) * cos1 * srcRes.loX2;
    return restirLuma(contrib);
}

// Final unbiased shading evaluation at receiver: fr * cosTheta1 * Lo_x2 * W.
vec3 restirShadeSample(vec3 diffuseColorDst, vec3 n1Dst, vec3 x1DstRel, RestirPtSample res)
{
    if((res.flags & RESTIR_PT_FLAG_VALID) == 0u || res.W <= 0.0)
    {
        return vec3(0.0);
    }
    vec3 w1Dst;
    if((res.flags & RESTIR_PT_FLAG_IS_MISS) != 0u)
    {
        w1Dst = res.x2PosRel;
    }
    else
    {
        vec3 toX2 = res.x2PosRel - x1DstRel;
        float lenSq = dot(toX2, toX2);
        if(lenSq <= 1.0e-10) return vec3(0.0);
        w1Dst = toX2 * inversesqrt(lenSq);
    }
    const float cos1 = max(dot(n1Dst, w1Dst), 0.0);
    if(cos1 <= 1.0e-5) return vec3(0.0);
    return clamp((diffuseColorDst * RESTIR_PT_INV_PI) * cos1 * res.loX2 * res.W,
                 vec3(0.0), vec3(60000.0));
}

// Refresh source segment length and cosTheta2_q after adopting a shifted path!
void restirUpdateShiftedGeomMeta(inout RestirPtSample r, vec3 newX1Rel)
{
    if((r.flags & RESTIR_PT_FLAG_IS_MISS) != 0u)
    {
        r.d_q = 0.0;
        r.cosTheta2_q = 1.0;
        return;
    }
    vec3 toX2 = r.x2PosRel - newX1Rel;
    float d = length(toX2);
    r.d_q = d;
    r.cosTheta2_q = (d > 1.0e-5) ? clamp(dot(r.n2, -(toX2 / d)), 0.0, 1.0) : 0.0;
}

// Strictly symmetric Footprint + grazing-angle + Jacobian range gate (0 bias!).
// Forward Jacobian |J_{src->dst}| = (d_src^2 * cos2_dst) / (d_dst^2 * cos2_src).
bool restirCheckGeometryAndFootprint(
    RestirPtSample srcRes,
    vec3 x1DstRel,
    vec3 n1Dst,
    float dMin,
    out float outJ
)
{
    outJ = 0.0;
    if((srcRes.flags & RESTIR_PT_FLAG_VALID) == 0u)
    {
        return false;
    }
    if((srcRes.flags & RESTIR_PT_FLAG_IS_MISS) != 0u)
    {
        if(dot(n1Dst, srcRes.x2PosRel) <= 1.0e-4)
        {
            return false;
        }
        outJ = 1.0;
        return true;
    }

    // Symmetric material gate: only reconnect rough diffuse / SHaRC-hit x2.
    if((srcRes.flags & RESTIR_PT_FLAG_RECONNECTABLE) == 0u)
    {
        return false;
    }

    const float dSrc = srcRes.d_q;
    if(dSrc < dMin)
    {
        return false;
    }
    const vec3 toX2Dst = srcRes.x2PosRel - x1DstRel;
    const float dDstSq = dot(toX2Dst, toX2Dst);
    const float dDst = sqrt(max(dDstSq, 0.0));
    if(dDst < dMin)
    {
        return false;
    }

    const vec3 w1Dst = toX2Dst / dDst;
    if(dot(n1Dst, w1Dst) <= 1.0e-4)
    {
        return false;
    }

    // Symmetric grazing-angle gate on BOTH src and dst sides (>= 0.10).
    const float cos2Src = srcRes.cosTheta2_q;
    const float cos2Dst = dot(srcRes.n2, -w1Dst);
    if(cos2Src < 0.10 || cos2Dst < 0.10)
    {
        return false;
    }

    // Forward Jacobian in solid-angle measure (verified 2x closer -> 4x radiance).
    const float J = (dSrc * dSrc * cos2Dst) / max(dDstSq * cos2Src, 1.0e-12);
    // Symmetric range gate [0.1, 10.0]: NEVER clamp J (would introduce dark corner bias).
    if(!(J >= 0.1 && J <= 10.0))
    {
        return false;
    }
    outJ = J;
    return true;
}

#endif // ORION_RESTIR_PT_COMMON_GLSL
